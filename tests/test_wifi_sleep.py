"""Host tests for CYW43455 Wi-Fi power save during light sleep (WLC_SET_PM / mpc)."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

import source_tree

ROOT = source_tree.ROOT
PI = ROOT / source_tree.PI

DRIVER_CPP = r"""
#include "wifi_sleep_policy.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>

namespace {

using malum::wifi_sleep::Mode;
using malum::wifi_sleep::Outcome;
using malum::wifi_sleep::Session;

struct FakeWifi {
    bool is_ready = true;
    bool is_connected = false;
    bool fail_get_pm = false;
    bool fail_set_pm = false;
    bool fail_get_mpc = false;
    bool fail_set_mpc = false;

    uint32_t pm = 2u;  /* firmware default PM_FAST */
    uint32_t mpc = 0u; /* mpc=0 while active */
    uint32_t get_pm_calls = 0u;
    uint32_t set_pm_calls = 0u;
    uint32_t get_mpc_calls = 0u;
    uint32_t set_mpc_calls = 0u;

    bool ready() const noexcept { return is_ready; }
    bool connected() const noexcept { return is_connected; }

    bool get_power_save(uint32_t &mode) noexcept {
        ++get_pm_calls;
        if (fail_get_pm) return false;
        mode = pm;
        return true;
    }

    bool set_power_save(uint32_t mode) noexcept {
        ++set_pm_calls;
        if (fail_set_pm) return false;
        pm = mode;
        return true;
    }

    bool get_mpc(uint32_t &value) noexcept {
        ++get_mpc_calls;
        if (fail_get_mpc) return false;
        value = mpc;
        return true;
    }

    bool set_mpc(uint32_t value) noexcept {
        ++set_mpc_calls;
        if (fail_set_mpc) return false;
        mpc = value;
        return true;
    }

    uint32_t total_calls() const noexcept {
        return get_pm_calls + set_pm_calls + get_mpc_calls + set_mpc_calls;
    }

    void reset_counts() noexcept { get_pm_calls = set_pm_calls = get_mpc_calls = set_mpc_calls = 0u; }
};

void test_normal_sleep_connected_and_idle() {
    /* Connected: WLC_SET_PM 2 -> 1 -> 2, mpc untouched. */
    {
        FakeWifi w{};
        w.is_connected = true;
        w.pm = 2u;
        Session s{};

        const auto enter = s.will_sleep(w);
        assert(enter.outcome == Outcome::EnteredPowerSave && enter.previous == 2u);
        assert(s.active() == Mode::PowerSave && w.pm == 1u);
        assert(w.get_mpc_calls == 0u && w.set_mpc_calls == 0u);

        w.reset_counts();
        const auto wake = s.did_wake(w);
        assert(wake.outcome == Outcome::RestoredPowerSave && wake.previous == 2u);
        assert(s.active() == Mode::None && w.pm == 2u);
        assert(w.set_pm_calls == 1u && w.set_mpc_calls == 0u);

        /* Extra did_wake does nothing. */
        w.reset_counts();
        assert(s.did_wake(w).outcome == Outcome::Skipped);
        assert(w.total_calls() == 0u);
    }

    /* Not connected: mpc 0 -> 1 -> 0, WLC_SET_PM untouched. */
    {
        FakeWifi w{};
        w.is_connected = false;
        w.mpc = 0u;
        Session s{};

        const auto enter = s.will_sleep(w);
        assert(enter.outcome == Outcome::EnteredMpc && enter.previous == 0u);
        assert(s.active() == Mode::Mpc && w.mpc == 1u);
        assert(w.get_pm_calls == 0u && w.set_pm_calls == 0u);

        w.reset_counts();
        const auto wake = s.did_wake(w);
        assert(wake.outcome == Outcome::RestoredMpc && wake.previous == 0u);
        assert(s.active() == Mode::None && w.mpc == 0u);
        assert(w.set_mpc_calls == 1u && w.set_pm_calls == 0u);
    }
}

void test_cancelled_sleep() {
    FakeWifi w{};
    w.is_connected = true;
    w.pm = 0u; /* PM_OFF (e.g. malum_wifi_fast no-sleep) */
    Session s{};

    assert(s.will_sleep(w).outcome == Outcome::EnteredPowerSave);
    assert(w.pm == 1u);
    /* WillNotSleep calls did_wake(Reason::Never) -> restores 0. */
    const auto wake = s.did_wake(w);
    assert(wake.outcome == Outcome::RestoredPowerSave && wake.previous == 0u);
    assert(w.pm == 0u && s.active() == Mode::None);
}

void test_two_sleeps_in_a_row() {
    FakeWifi w{};
    Session s{};

    /* Sleep 1: connected, pm 0 -> 1 -> 0. */
    w.is_connected = true;
    w.pm = 0u;
    assert(s.will_sleep(w).outcome == Outcome::EnteredPowerSave);
    assert(w.pm == 1u);
    assert(s.did_wake(w).outcome == Outcome::RestoredPowerSave);
    assert(w.pm == 0u);

    /* Sleep 2: disconnected, mpc 0 -> 1 -> 0. */
    w.is_connected = false;
    w.mpc = 0u;
    w.reset_counts();
    assert(s.will_sleep(w).outcome == Outcome::EnteredMpc);
    assert(w.mpc == 1u && w.set_pm_calls == 0u);
    assert(s.did_wake(w).outcome == Outcome::RestoredMpc);
    assert(w.mpc == 0u && s.active() == Mode::None);
}

void test_no_answer() {
    /* Get fails -> do not call set, do not record state, wake does nothing. */
    {
        FakeWifi w{};
        w.is_connected = true;
        w.fail_get_pm = true;
        Session s{};
        assert(s.will_sleep(w).outcome == Outcome::Failed);
        assert(w.set_pm_calls == 0u && s.active() == Mode::None);
        w.reset_counts();
        assert(s.did_wake(w).outcome == Outcome::Skipped);
        assert(w.total_calls() == 0u);
    }
    /* Set fails -> do not record state, wake does nothing. */
    {
        FakeWifi w{};
        w.is_connected = false;
        w.fail_set_mpc = true;
        Session s{};
        assert(s.will_sleep(w).outcome == Outcome::Failed);
        assert(s.active() == Mode::None);
        w.reset_counts();
        assert(s.did_wake(w).outcome == Outcome::Skipped);
        assert(w.total_calls() == 0u);
    }
    /* Restore fails on wake -> clears active state anyway and never loops. */
    {
        FakeWifi w{};
        w.is_connected = true;
        w.pm = 2u;
        Session s{};
        assert(s.will_sleep(w).outcome == Outcome::EnteredPowerSave);
        w.fail_set_pm = true;
        assert(s.did_wake(w).outcome == Outcome::Failed);
        assert(s.active() == Mode::None);
    }
}

void test_wifi_off() {
    FakeWifi w{};
    w.is_ready = false;
    w.is_connected = true;
    Session s{};
    assert(s.will_sleep(w).outcome == Outcome::Skipped);
    assert(s.did_wake(w).outcome == Outcome::Skipped);
    assert(w.total_calls() == 0u);
}

} // namespace

int main() {
    static_assert(malum::wifi_sleep::kSleepWaitTimeoutUs == 500000u);
    test_normal_sleep_connected_and_idle();
    test_cancelled_sleep();
    test_two_sleeps_in_a_row();
    test_no_answer();
    test_wifi_off();
    std::puts("wifi sleep: PASS");
    return 0;
}
"""


class TestWifiSleep(unittest.TestCase):
    def test_wifi_policy(self) -> None:
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "wifi_sleep_driver.cpp"
            exe = Path(tmp) / "wifi_sleep_driver"
            src.write_text(DRIVER_CPP)
            subprocess.run(
                [cxx, "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
                 *source_tree.KEXT.includes, str(src), "-o", str(exe)],
                check=True,
            )
            out = subprocess.run([exe], check=True, capture_output=True, text=True, timeout=60).stdout
            self.assertIn("wifi sleep: PASS", out)

    def test_wiring_in_far_text(self) -> None:
        board = (PI / "board.toml").read_text()
        self.assertEqual(board.count('"wifi_native_boot.cpp"'), 3)
        self.assertEqual(board.count('"cyw43455_link.cpp"'), 3)
        boot_cpp = (ROOT / "drivers/cyw43455/wifi_native_boot.cpp").read_text()
        self.assertIn("service_sleep(*station);", boot_cpp)
        self.assertIn("[malum:sleep] wifi pm=1", boot_cpp)
        self.assertIn("[malum:sleep] wifi mpc=1", boot_cpp)
        entry = (PI / "kext/malum_pi5_entry.cpp").read_text()
        self.assertIn("malum::wifi_native::will_sleep()", entry)
        self.assertIn("malum::wifi_native::did_wake()", entry)


if __name__ == "__main__":
    unittest.main()
