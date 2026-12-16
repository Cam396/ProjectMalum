"""Host tests for malum-kext/malum_pi5_entry.cpp (boot disk search & startup ordering)."""

import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TESTS = Path(__file__).resolve().parent
KEXT = TESTS.parent / "malum-kext"


class TestRootSearch(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        tmp_path = Path(tmp.name)

        subprocess.run(
            [sys.executable, str(KEXT / "gen_vma2_kpi.py"), "--synthetic", "--out-dir", str(tmp_path)],
            check=True,
            capture_output=True,
        )
        cls.exe = tmp_path / "root_search_driver"
        subprocess.run(
            [
                cxx,
                "-std=c++20",
                "-O2",
                "-DMALUM_HOST_TEST",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-I",
                str(KEXT),
                "-I",
                str(tmp_path),
                str(TESTS / "root_search_driver.cpp"),
                str(KEXT / "malum_pi5_entry.cpp"),
                "-o",
                str(cls.exe),
            ],
            check=True,
        )

    def test_disabled_passthrough(self):
        subprocess.run([str(self.exe), "disabled"], check=True)

    def test_startup_ordering_and_retry(self):
        subprocess.run([str(self.exe), "ordering_and_retry"], check=True)


if __name__ == "__main__":
    unittest.main()
