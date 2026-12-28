"""Veneers for CFINV and RMIF (malum-xlate/flagm_veneer.h) and the memory for them (malum-kext/flagm_veneers.cpp)."""
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TESTS = Path(__file__).resolve().parent
KEXT = TESTS.parent / "malum-kext"
XLATE = TESTS.parent / "malum-xlate"


class FlagmVeneer(unittest.TestCase):
    @unittest.skipUnless(shutil.which("aarch64-linux-gnu-gcc") and shutil.which("qemu-aarch64"),
                         "needs aarch64-linux-gnu-gcc and qemu-aarch64")
    def test_against_the_instructions(self) -> None:
        with tempfile.TemporaryDirectory() as directory:
            exe = Path(directory) / "diff"
            subprocess.run(["aarch64-linux-gnu-gcc", "-static", "-O2", "-Wall", "-Wextra", "-Werror", "-march=armv8.4-a",
                            "-I", str(XLATE), str(TESTS / "flagm_veneer_diff.c"), "-o", str(exe)], check=True)
            done = subprocess.run(["qemu-aarch64", "-cpu", "max", str(exe)], capture_output=True, text=True, timeout=120)
        self.assertEqual(done.returncode, 0, done.stdout + done.stderr)
        self.assertTrue(done.stdout.endswith("PASS\n"), done.stdout)

    def test_memory(self) -> None:
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        with tempfile.TemporaryDirectory() as directory:
            subprocess.run([sys.executable, str(KEXT / "gen_vma2_kpi.py"), "--synthetic", "--out-dir", directory],
                           check=True, capture_output=True)
            exe = Path(directory) / "driver"
            subprocess.run([cxx, "-std=c++20", "-Wall", "-Wextra", "-Werror", "-DMALUM_HOST_TEST", "-I", str(KEXT), "-I",
                            directory, str(TESTS / "flagm_veneers_driver.cpp"), str(KEXT / "flagm_veneers.cpp"), "-o",
                            str(exe)], check=True)
            done = subprocess.run([str(exe)], capture_output=True, text=True, timeout=60)
        self.assertEqual((done.returncode, done.stdout), (0, "ok\n"))


if __name__ == "__main__":
    unittest.main()
