"""Host tests for Phase 12: HDMI hot-plug, cursor/scanout composition, and HiDPI mode tables."""

import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TESTS = Path(__file__).resolve().parent
KEXT = TESTS.parent / "malum-kext"


class TestDisplay(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        tmp_path = Path(tmp.name)
        cls.exe = tmp_path / "display_driver"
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
                str(TESTS / "display_driver.cpp"),
                "-o",
                str(cls.exe),
            ],
            check=True,
        )

    def run_case(self, name: str) -> None:
        subprocess.run([str(self.exe), name], check=True)

    def test_headers_are_freestanding(self):
        clangxx = shutil.which("clang++")
        if not clangxx:
            self.skipTest("clang++ not available")
        for hdr in ("display_hotplug.hpp", "display_scanout.hpp", "display_modes.hpp"):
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
                    str(KEXT / hdr),
                ],
                check=True,
            )

    def test_hotplug_identity(self):
        self.run_case("hotplug_identity")

    def test_hotplug_monitor(self):
        self.run_case("hotplug_monitor")

    def test_hotplug_modes_and_notify(self):
        self.run_case("hotplug_modes_and_notify")

    def test_scanout_and_cursor(self):
        self.run_case("scanout_and_cursor")

    def test_display_modes_hidpi(self):
        self.run_case("display_modes_hidpi")

    def test_display_modes_cta_4k_1440p144(self):
        self.run_case("display_modes_cta_4k_1440p144")


    def test_mailbox_display_settings_and_explicit_display_selection(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            self.skipTest("no host C++ compiler")
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "mbox_display_driver"
            subprocess.run(
                [sys.executable, str(KEXT / "gen_vma2_kpi.py"), "--synthetic", "--out-dir", td],
                check=True,
                capture_output=True,
            )
            subprocess.run(
                [
                    cxx,
                    "-std=c++20",
                    "-O2",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-pthread",
                    "-I",
                    td,
                    "-I",
                    str(KEXT),
                    str(TESTS / "mbox_display_driver.cpp"),
                    "-o",
                    str(exe),
                ],
                check=True,
            )
            subprocess.run([str(exe)], check=True)

        # Verify display_bcm2712.cpp never uses unqualified primary display mailbox ops
        disp_src = (KEXT / "display_bcm2712.cpp").read_text()
        for forbidden in (
            "mbox::blank_screen(",
            "mbox::wait_vsync(",
            "mbox::set_virtual_offset(",
            "mbox::alloc_framebuffer(",
        ):
            self.assertNotIn(forbidden, disp_src, f"Unqualified mailbox call in display_bcm2712.cpp: {forbidden}")

if __name__ == "__main__":
    unittest.main()
