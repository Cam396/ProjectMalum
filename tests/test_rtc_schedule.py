# SPDX-License-Identifier: MIT
"""Host tests for rtc_bcm2712.cpp scheduled wake (EL2 CNTPCT) and scheduled power-on (DA9091 alarm)."""

import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
KEXT = ROOT / "core" / "kext"
BCM2712 = ROOT / "drivers" / "bcm2712"
PI5_KEXT = ROOT / "boards" / "raspberry-pi-5" / "kext"


class TestRtcSchedule(unittest.TestCase):
    def test_scheduled_wake_and_power_on(self) -> None:
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        env = {k: v for k, v in os.environ.items() if k != "CPPFLAGS"}
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "rtc_schedule_driver"
            subprocess.run(
                [sys.executable, str(KEXT / "gen_vma2_kpi.py"), "--synthetic", "--out-dir", td],
                check=True,
                stdout=subprocess.DEVNULL,
            )
            for flags in (["-O0", "-g"], ["-O2", "-DNDEBUG"]):
                subprocess.run(
                    [
                        cxx,
                        "-std=c++20",
                        "-Wall",
                        "-Wextra",
                        "-Werror",
                        *flags,
                        f"-I{KEXT}",
                        f"-I{BCM2712}",
                        f"-I{PI5_KEXT}",
                        f"-I{td}",
                        str(ROOT / "tests" / "rtc_schedule_driver.cpp"),
                        str(BCM2712 / "rtc_bcm2712.cpp"),
                        "-o",
                        str(exe),
                    ],
                    env=env,
                    check=True,
                )
                for mode in ("no_sleep", "with_sleep", "power_on"):
                    done = subprocess.run([str(exe), mode], env=env, timeout=120)
                    self.assertEqual(done.returncode, 0, f"failed mode={mode} flags={flags}")


if __name__ == "__main__":
    unittest.main()
