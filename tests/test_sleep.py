"""Host tests for the Pi 5 sleep kext policy, wiring, and KPI definitions."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

import source_tree

TESTS = Path(__file__).resolve().parent
ROOT = source_tree.ROOT
PI = ROOT / source_tree.PI


class TestSleep(unittest.TestCase):
    def test_policy(self) -> None:
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        with tempfile.TemporaryDirectory() as tmp:
            exe = Path(tmp) / "sleep_driver"
            subprocess.run(
                [cxx, "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror", "-fsanitize=undefined",
                 *source_tree.KEXT.includes, TESTS / "sleep_driver.cpp", "-o", exe],
                check=True,
            )
            out = subprocess.run([exe], check=True, capture_output=True, text=True, timeout=60).stdout
            self.assertIn("sleep: PASS", out)

    def test_enable_after_find_bsd_root(self) -> None:
        entry = (PI / "kext/malum_pi5_entry.cpp").read_text()
        self.assertEqual(entry.count("sleep::enable()"), 1)
        self.assertLess(entry.index("= kpi_IOFindBSDRoot("), entry.index("malum::sleep::enable()"))
        self.assertLess(entry.index("malum::sleep::add_hook("), entry.index("malum::sleep::enable()"))

    def test_kpi_and_board_wiring(self) -> None:
        gen = (ROOT / "core/kext/gen_vma2_kpi.py").read_text()
        kpi = (ROOT / "core/kext/vma2_kpi.hpp").read_text()
        board = (PI / "board.toml").read_text()
        self.assertIn('("kpi_registerPrioritySleepWakeInterest", "_registerPrioritySleepWakeInterest")', gen)
        self.assertIn("kpi_registerPrioritySleepWakeInterest(", kpi)
        self.assertEqual(board.count('"sleep_pi5.cpp"'), 2)


if __name__ == "__main__":
    unittest.main()
