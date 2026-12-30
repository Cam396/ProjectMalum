// SPDX-License-Identifier: MIT
/* Host tests for the pure sleep policy, hook table, enable decision, and message/reason decoding. */
#include "sleep_pi5.hpp"
#include "sleep_policy.hpp"

#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include <string>
#include <vector>

using namespace malum::sleep;
using namespace malum::sleep_policy;

namespace {

std::vector<std::string> g_events;
bool g_a_ready = true;
bool g_b_ready = true;

bool ready_a(Kind k) noexcept {
    assert(k == Kind::Light);
    g_events.push_back("ready:a");
    return g_a_ready;
}

void sleep_a(Kind k) noexcept {
    assert(k == Kind::Light);
    g_events.push_back("sleep:a");
}

void wake_a(Kind k, Reason r) noexcept {
    assert(k == Kind::Light);
    g_events.push_back(std::string("wake:a:") + reason_name(static_cast<uint32_t>(r)));
}

bool ready_b(Kind k) noexcept {
    assert(k == Kind::Light);
    g_events.push_back("ready:b");
    return g_b_ready;
}

void sleep_b(Kind k) noexcept {
    assert(k == Kind::Light);
    g_events.push_back("sleep:b");
}

void wake_b(Kind k, Reason r) noexcept {
    assert(k == Kind::Light);
    g_events.push_back(std::string("wake:b:") + reason_name(static_cast<uint32_t>(r)));
}

void test_requested() {
    assert(!is_requested(nullptr, nullptr));
    assert(!is_requested("", ""));
    assert(!is_requested("malum_pi5=1", "console=serial0"));
    assert(!is_requested("malum_sleep=0", ""));
    assert(!is_requested("", "malum_sleep=0"));
    assert(!is_requested("malum_sleep=10 xmalum_sleep=1 malum_sleep=1x", ""));

    assert(is_requested("malum_sleep=1", ""));
    assert(is_requested("-v malum_sleep=1 malum_pi5=1", nullptr));
    assert(is_requested(nullptr, "root=PARTUUID=x\tmalum_sleep=1\n"));
    assert(is_requested("", "malum_sleep=1\r\n"));

    /* Explicit malum_sleep=0 in boot-args overrides cmdline.txt, and last word wins. */
    assert(!is_requested("malum_sleep=0", "malum_sleep=1"));
    assert(!is_requested("malum_sleep=1 malum_sleep=0", ""));
    assert(is_requested("malum_sleep=0 malum_sleep=1", ""));
    assert(is_requested("malum_sleep=1", "malum_sleep=0"));
}

void test_wake_spi_and_messages() {
    assert(!valid_wake_spi(0u));
    assert(!valid_wake_spi(31u));
    assert(valid_wake_spi(32u));
    assert(valid_wake_spi(276u));
    assert(valid_wake_spi(511u));
    assert(!valid_wake_spi(512u));

    assert(classify_message(0xe0000280u) == Notice::WillSleep);
    assert(classify_message(0xe0000290u) == Notice::WillNotSleep);
    assert(classify_message(0xe0000320u) == Notice::WillPowerOn);
    assert(classify_message(0xe0000270u) == Notice::Ignore);
    assert(classify_message(0xe0000300u) == Notice::Ignore);
    assert(classify_message(0u) == Notice::Ignore);

    assert(sanitize_reason(0u) == 0u && !strcmp(reason_name(0u), "never"));
    assert(sanitize_reason(1u) == 1u && !strcmp(reason_name(1u), "button"));
    assert(sanitize_reason(2u) == 2u && !strcmp(reason_name(2u), "interrupt"));
    assert(sanitize_reason(3u) == 3u && !strcmp(reason_name(3u), "time"));
    assert(sanitize_reason(4u) == 4u && !strcmp(reason_name(4u), "network"));
    assert(sanitize_reason(5u) == 0u && !strcmp(reason_name(99u), "never"));
    assert(sanitize_reason(~0ULL) == 0u);

    const uint8_t mac[6] = {0x02u, 0x4du, 0x61u, 0x6cu, 0x75u, 0x6du};
    assert(pack_wake_net_cfg(512u, 2u) == (512ULL | (2ULL << 16)));
    assert(pack_wake_net_mac(mac) == 0x6d756c614d02ULL);
}

void test_hook_table() {
    HookTable<Hook, 3u> t;
    assert(!t.add({nullptr, nullptr, nullptr, nullptr}));
    assert(!t.add({"", nullptr, nullptr, nullptr}));
    assert(t.add({"a", ready_a, sleep_a, wake_a}));
    assert(t.add({"null_cbs", nullptr, nullptr, nullptr}));
    assert(t.add({"b", ready_b, sleep_b, wake_b}));
    assert(!t.add({"overflow", nullptr, nullptr, nullptr}));
    assert(t.count() == 3u);

    g_events.clear();
    g_a_ready = true;
    g_b_ready = true;
    assert(t.first_unready(Kind::Light) == nullptr);
    assert((g_events == std::vector<std::string>{"ready:a", "ready:b"}));

    g_events.clear();
    t.run_will_sleep(Kind::Light);
    t.run_did_wake(Kind::Light, Reason::Button);
    assert((g_events == std::vector<std::string>{"sleep:a", "sleep:b", "wake:b:button", "wake:a:button"}));

    t.lock();
    assert(t.locked());
    HookTable<Hook, 4u> t2;
    t2.lock();
    assert(!t2.add({"late", nullptr, nullptr, nullptr}));
}

void test_enable_decisions() {
    /* 1. Not requested: silent no-op, touches nothing, still locks table. */
    {
        HookTable<Hook> t;
        assert(t.add({"a", ready_a, sleep_a, wake_a}));
        g_events.clear();
        bool queried = false, registered = false, enabled = false;
        const auto out = try_enable(
            false, t, Kind::Light,
            [&]() noexcept -> uint64_t {
                queried = true;
                return 1u;
            },
            [&]() noexcept -> bool {
                registered = true;
                return true;
            },
            [&]() noexcept -> bool {
                enabled = true;
                return true;
            });
        assert(!out.enabled && !out.refused_by && !out.why);
        assert(!queried && !registered && !enabled && g_events.empty());
        assert(t.locked() && !t.add({"late", nullptr, nullptr, nullptr}));
    }

    /* 2. EL2 SLEEP_KIND != 1 (0, 2, or error -1): refuses before hooks, interest, or SLEEP_ENABLE. */
    for (uint64_t bad_kind : {uint64_t{0u}, uint64_t{2u}, static_cast<uint64_t>(-1LL)}) {
        HookTable<Hook> t;
        assert(t.add({"a", ready_a, sleep_a, wake_a}));
        g_events.clear();
        bool registered = false, enabled = false;
        const auto out = try_enable(
            true, t, Kind::Light, [&]() noexcept -> uint64_t { return bad_kind; },
            [&]() noexcept -> bool {
                registered = true;
                return true;
            },
            [&]() noexcept -> bool {
                enabled = true;
                return true;
            });
        assert(!out.enabled && !strcmp(out.refused_by, "el2") && out.why != nullptr);
        assert(g_events.empty() && !registered && !enabled);
    }

    /* 3. Hook ready() returns false: refuses with hook name, does not register interest or call SLEEP_ENABLE. */
    {
        HookTable<Hook> t;
        assert(t.add({"a", ready_a, sleep_a, wake_a}));
        assert(t.add({"b", ready_b, sleep_b, wake_b}));
        g_a_ready = true;
        g_b_ready = false;
        g_events.clear();
        bool registered = false, enabled = false;
        const auto out = try_enable(
            true, t, Kind::Light, []() noexcept -> uint64_t { return 1u; },
            [&]() noexcept -> bool {
                registered = true;
                return true;
            },
            [&]() noexcept -> bool {
                enabled = true;
                return true;
            });
        assert(!out.enabled && !strcmp(out.refused_by, "b") && !strcmp(out.why, "not ready"));
        assert(!registered && !enabled);
    }

    /* 4. registerPrioritySleepWakeInterest fails: does not call SLEEP_ENABLE. */
    {
        HookTable<Hook> t;
        assert(t.add({"a", ready_a, sleep_a, wake_a}));
        g_a_ready = true;
        bool enabled = false;
        const auto out = try_enable(
            true, t, Kind::Light, []() noexcept -> uint64_t { return 1u; },
            []() noexcept -> bool { return false; },
            [&]() noexcept -> bool {
                enabled = true;
                return true;
            });
        assert(!out.enabled && !strcmp(out.refused_by, "xnu") && !enabled);
    }

    /* 5. SLEEP_ENABLE returns error: reports refusal. */
    {
        HookTable<Hook> t;
        assert(t.add({"a", ready_a, sleep_a, wake_a}));
        g_a_ready = true;
        const auto out = try_enable(
            true, t, Kind::Light, []() noexcept -> uint64_t { return 1u; },
            []() noexcept -> bool { return true; }, []() noexcept -> bool { return false; });
        assert(!out.enabled && !strcmp(out.refused_by, "el2"));
    }

    /* 6. Everything succeeds: enables in strict order. */
    {
        HookTable<Hook> t;
        assert(t.add({"a", ready_a, sleep_a, wake_a}));
        g_a_ready = true;
        g_events.clear();
        const auto out = try_enable(
            true, t, Kind::Light,
            []() noexcept -> uint64_t {
                g_events.push_back("kind");
                return 1u;
            },
            []() noexcept -> bool {
                g_events.push_back("interest");
                return true;
            },
            []() noexcept -> bool {
                g_events.push_back("enable");
                return true;
            });
        assert(out.enabled && !out.refused_by && !out.why);
        assert((g_events == std::vector<std::string>{"kind", "ready:a", "interest", "enable"}));
    }
}

} // namespace

int main() {
    test_requested();
    test_wake_spi_and_messages();
    test_hook_table();
    test_enable_decisions();
    puts("sleep: PASS");
    return 0;
}
