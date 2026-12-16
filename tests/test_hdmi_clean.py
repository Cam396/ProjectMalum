"""Host tests for the clean-room BCM2712 HDMI driver header (docs/HDMI_SPEC.md section 6)."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

TESTS = Path(__file__).resolve().parent
KEXT = TESTS.parent / "malum-kext"
HEADER = KEXT / "hdmi_bcm2712_clean.hpp"
DRIVER = TESTS / "hdmi_clean_driver.cpp"


class TestHdmiClean(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.exe = Path(tmp.name) / "hdmi_clean_driver"
        subprocess.run(
            [
                cxx,
                "-std=c++20",
                "-O2",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-I",
                str(KEXT),
                str(DRIVER),
                "-o",
                str(cls.exe),
            ],
            check=True,
        )

    def run_case(self, name: str) -> None:
        subprocess.run([str(self.exe), name], check=True)

    def test_header_is_freestanding(self):
        clangxx = shutil.which("clang++")
        if not clangxx:
            self.skipTest("clang++ not available")
        subprocess.run(
            [
                clangxx,
                "--target=aarch64-none-elf",
                "-std=c++20",
                "-ffreestanding",
                "-mgeneral-regs-only",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-x",
                "c++-header",
                "-fsyntax-only",
                str(HEADER),
            ],
            check=True,
        )

    def test_port_descriptors(self):
        self.run_case("port_descriptors")

    def test_mode_validation(self):
        self.run_case("mode_validation")

    def test_hdmi20_scrambling_and_scdc(self):
        self.run_case("hdmi20_scdc")

    def test_vc6_pll_synthesis(self):
        self.run_case("vc6_pll_synthesis")

    def test_vc6_pll_roundtrip(self):
        self.run_case("vc6_pll_roundtrip")

    def test_pixelvalve_encode_decode_verify(self):
        self.run_case("pixelvalve")

    def test_dual_display_plan_routing(self):
        self.run_case("dual_display")


if __name__ == "__main__":
    unittest.main()
