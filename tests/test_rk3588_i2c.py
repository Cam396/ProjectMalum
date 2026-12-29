# SPDX-License-Identifier: MIT
"""Host contract tests and synthetic ARM64 kext compile check for RK3588 I2C."""

import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
KEXT = ROOT / "core" / "kext"
DRIVERS = ROOT / "drivers" / "experimental" / "rk3588"
HOST_CXX = "/usr/bin/clang++" if Path("/usr/bin/clang++").exists() else "clang++"


class TestRk3588I2c(unittest.TestCase):
    def test_host_controller_model(self) -> None:
        env = {k: v for k, v in os.environ.items() if k != "CPPFLAGS"}
        src = ROOT / "tests" / "rk3588_i2c_host_test.cpp"
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "rk3588_i2c_host_test"
            for flags in (["-O0", "-g"], ["-O2", "-DNDEBUG"]):
                with self.subTest(flags=flags):
                    subprocess.run(
                        [HOST_CXX, "-std=c++20", "-Wall", "-Wextra", "-Werror", *flags, f"-I{DRIVERS}", str(src),
                         "-o", str(exe)],
                        env=env,
                        check=True,
                    )
                    done = subprocess.run([str(exe)], env=env, capture_output=True, text=True, timeout=60, check=True)
                    self.assertIn("ALL PASS", done.stdout)

    def test_rock5b_synthetic_kext_compile(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            done = subprocess.run(
                [sys.executable, str(KEXT / "build_malum_kext.py"), "--board", "rock-5b", "--experimental",
                 "--compile-only", "--synthetic-kpi", "--build-dir", td],
                cwd=ROOT,
                capture_output=True,
                text=True,
                timeout=120,
            )
            self.assertEqual(done.returncode, 0, done.stdout + done.stderr)


if __name__ == "__main__":
    unittest.main()
