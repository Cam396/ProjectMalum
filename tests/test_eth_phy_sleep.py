"""Host tests for Ethernet PHY power-down during light sleep (IEEE 802.3 clause 22)."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

import source_tree

ROOT = source_tree.ROOT
PI = ROOT / source_tree.PI

DRIVER_CPP = r"""
#include "eth_sleep_policy.hpp"

#include <cassert>
#include <cstdint>
#include <cstdio>

namespace {

using malum::eth_sleep::Outcome;
using malum::eth_sleep::PhySession;

struct FakePhy {
    bool is_online = true;
    bool is_raw = false;
    bool wol_on = false;
    int fail_read_reg = -1;
    bool return_ffff = false;
    int fail_write_reg = -1;

    uint16_t regs[32]{0x1140u};
    uint32_t reads = 0u;
    uint32_t writes = 0u;
    uint32_t write_regs[16]{};
    uint16_t write_vals[16]{};

    bool online() const noexcept { return is_online; }
    bool raw_active() const noexcept { return is_raw; }
    bool wake_for_network() const noexcept { return wol_on; }

    int phy_read(uint32_t reg) noexcept {
        ++reads;
        if (static_cast<int>(reg) == fail_read_reg) return return_ffff ? 0xFFFF : -1;
        return regs[reg & 31u];
    }

    bool phy_write(uint32_t reg, uint16_t val) noexcept {
        if (writes < 16u) {
            write_regs[writes] = reg;
            write_vals[writes] = val;
        }
        ++writes;
        if (static_cast<int>(reg) == fail_write_reg) return false;
        regs[reg & 31u] = val;
        return true;
    }

    void reset_log() noexcept { reads = writes = 0u; }
};

void test_normal_sleep_and_exact_restore() {
    FakePhy phy{};
    phy.regs[0] = 0x1000u;
    phy.regs[4] = 0x05E1u; /* non-default pause + 100/10 advertisement */
    phy.regs[9] = 0x0200u; /* non-default 1000BASE-T FD only */
    PhySession s{};

    assert(s.will_sleep(phy) == Outcome::PoweredDown);
    assert(s.powered_down());
    assert(phy.writes == 1u && phy.write_regs[0] == 0u && phy.write_vals[0] == 0x1800u);
    assert((phy.regs[0] & 0x0800u) != 0u);

    /* Simulate PHY losing regs 4 and 9 across power-down. */
    phy.regs[4] = 0x0000u;
    phy.regs[9] = 0x0000u;
    phy.reset_log();

    assert(s.did_wake(phy) == Outcome::Woke);
    assert(!s.powered_down());
    assert(phy.writes == 3u);
    assert(phy.write_regs[0] == 4u && phy.write_vals[0] == 0x05E1u);
    assert(phy.write_regs[1] == 9u && phy.write_vals[1] == 0x0200u);
    assert(phy.write_regs[2] == 0u && phy.write_vals[2] == 0x1200u);
    assert(phy.regs[4] == 0x05E1u && phy.regs[9] == 0x0200u && phy.regs[0] == 0x1200u);

    /* Extra did_wake does nothing ("only undo what was really done"). */
    phy.reset_log();
    assert(s.did_wake(phy) == Outcome::Skipped);
    assert(phy.writes == 0u && phy.reads == 0u);
}

void test_cancelled_sleep() {
    FakePhy phy{};
    phy.regs[4] = 0x01A1u;
    phy.regs[9] = 0x0100u;
    PhySession s{};

    assert(s.will_sleep(phy) == Outcome::PoweredDown);
    assert(s.powered_down());
    phy.reset_log();

    /* WillNotSleep invokes did_wake(Reason::Never). */
    assert(s.did_wake(phy) == Outcome::Woke);
    assert(!s.powered_down());
    assert(phy.writes == 3u);
    assert(phy.regs[4] == 0x01A1u && phy.regs[9] == 0x0100u && phy.regs[0] == 0x1340u);
}

void test_two_sleeps_in_a_row() {
    FakePhy phy{};
    PhySession s{};

    phy.regs[4] = 0x01E1u;
    phy.regs[9] = 0x0300u;
    assert(s.will_sleep(phy) == Outcome::PoweredDown);
    assert(s.did_wake(phy) == Outcome::Woke);
    assert(phy.regs[4] == 0x01E1u && phy.regs[9] == 0x0300u && phy.regs[0] == 0x1340u);

    /* Second sleep sees different register contents and restores those. */
    phy.regs[0] = 0x2100u; /* 100 Mbit/s set by hand */
    phy.regs[4] = 0x0061u;
    phy.regs[9] = 0x0000u;
    phy.reset_log();
    assert(s.will_sleep(phy) == Outcome::PoweredDown);
    assert(phy.writes == 1u && phy.regs[0] == 0x2900u);
    phy.regs[4] = 0x1234u;
    phy.regs[9] = 0x5678u;
    phy.reset_log();
    assert(s.did_wake(phy) == Outcome::Woke);
    assert(phy.writes == 3u);
    assert(phy.regs[4] == 0x0061u && phy.regs[9] == 0x0000u && phy.regs[0] == 0x2100u);
}

void test_no_answer() {
    /* MDIO read timeout (-1): must not write BMCR or undo on wake. */
    {
        FakePhy phy{};
        phy.fail_read_reg = 4;
        PhySession s{};
        assert(s.will_sleep(phy) == Outcome::Failed);
        assert(!s.powered_down());
        assert(phy.writes == 0u);
        phy.reset_log();
        assert(s.did_wake(phy) == Outcome::Skipped);
        assert(phy.writes == 0u);
    }
    /* Floating MDIO bus (0xFFFF on reg 9): must not power down. */
    {
        FakePhy phy{};
        phy.fail_read_reg = 9;
        phy.return_ffff = true;
        PhySession s{};
        assert(s.will_sleep(phy) == Outcome::Failed);
        assert(!s.powered_down());
        assert(phy.writes == 0u);
    }
    /* BMCR write failure: must not mark powered_down, wake does nothing. */
    {
        FakePhy phy{};
        phy.regs[4] = 0x01E1u;
        phy.regs[9] = 0x0300u;
        phy.fail_write_reg = 0;
        PhySession s{};
        assert(s.will_sleep(phy) == Outcome::Failed);
        assert(!s.powered_down());
        phy.reset_log();
        assert(s.did_wake(phy) == Outcome::Skipped);
        assert(phy.writes == 0u);
    }
}

void test_wol_on_raw_active_and_offline() {
    /* Wake for network access ON: nothing changes. */
    {
        FakePhy phy{};
        phy.wol_on = true;
        phy.regs[4] = 0x01E1u;
        phy.regs[9] = 0x0300u;
        PhySession s{};
        assert(s.will_sleep(phy) == Outcome::Skipped);
        assert(!s.powered_down());
        assert(phy.reads == 0u && phy.writes == 0u);
        assert(s.did_wake(phy) == Outcome::Skipped);
        assert(phy.reads == 0u && phy.writes == 0u);
    }
    /* Network root disk (raw_active): never touch PHY. */
    {
        FakePhy phy{};
        phy.is_raw = true;
        PhySession s{};
        assert(s.will_sleep(phy) == Outcome::Skipped);
        assert(phy.reads == 0u && phy.writes == 0u);
    }
    /* Offline: never touch PHY. */
    {
        FakePhy phy{};
        phy.is_online = false;
        PhySession s{};
        assert(s.will_sleep(phy) == Outcome::Skipped);
        assert(phy.reads == 0u && phy.writes == 0u);
    }
}

} // namespace

int main() {
    test_normal_sleep_and_exact_restore();
    test_cancelled_sleep();
    test_two_sleeps_in_a_row();
    test_no_answer();
    test_wol_on_raw_active_and_offline();
    std::puts("eth phy sleep: PASS");
    return 0;
}
"""


class TestEthPhySleep(unittest.TestCase):
    def test_phy_policy(self) -> None:
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "eth_phy_sleep_driver.cpp"
            exe = Path(tmp) / "eth_phy_sleep_driver"
            src.write_text(DRIVER_CPP)
            subprocess.run(
                [cxx, "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
                 *source_tree.KEXT.includes, str(src), "-o", str(exe)],
                check=True,
            )
            out = subprocess.run([exe], check=True, capture_output=True, text=True, timeout=60).stdout
            self.assertIn("eth phy sleep: PASS", out)

    def test_wiring_in_far_text(self) -> None:
        board = (PI / "board.toml").read_text()
        self.assertEqual(board.count('"wake_on_lan_pi5.cpp"'), 3)
        wol_cpp = (PI / "kext/wake_on_lan_pi5.cpp").read_text()
        self.assertIn("eth_phy_will_sleep()", wol_cpp)
        self.assertIn("eth_phy_did_wake()", wol_cpp)
        self.assertIn("[malum:sleep] eth phy power-down", wol_cpp)
        self.assertIn("[malum:sleep] eth phy wake", wol_cpp)
        entry = (PI / "kext/malum_pi5_entry.cpp").read_text()
        self.assertIn("malum::wol::eth_phy_will_sleep()", entry)
        self.assertIn("malum::wol::eth_phy_did_wake()", entry)


if __name__ == "__main__":
    unittest.main()
