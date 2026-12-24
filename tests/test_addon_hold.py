"""Runs the hot-plug and add-on functions of display_bcm2712.cpp against a Pi whose monitor comes and goes."""
import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
KEXT = ROOT / "malum-kext"
# in the order of the source, so that each one is defined before its callers
FUNCTIONS = ("addon_watching", "tell_hotplug", "resend_hotplug_locked", "send_hotplug", "set_display_blank",
             "offscreen_desktop", "hvs_frame_count", "scanout_busy_locked", "scanout_arm_locked", "scanout_extra",
             "scanout_setup", "scanout_acquire_for_display", "scanout_flip_for_display", "addon_view", "addon_target",
             "hp_set_connection", "hold_for_addon", "follow_addon", "hp_connect", "addon_stands_in",
             "poll_dual_connector", "addon_monitor")


def function(source: str, name: str) -> str:
    """The definition of a function at the start of a line, up to the brace that closes it."""
    m = re.search(rf"^(?:\[\[gnu::cold\]\] )?(?:static )?(?:void|bool|IOReturn|uint32_t|ScanoutResult) {name}\([^;]*?"
                  rf"noexcept \{{\n.*?^\}}\n", source, re.M | re.S)
    if not m:
        raise AssertionError(f"{name} not found")
    return m.group(0)


class TestAddonHold(unittest.TestCase):
    def test_monitor_comes_and_goes(self) -> None:
        source = (KEXT / "display_bcm2712.cpp").read_text(encoding="utf-8")
        guards = [re.search(rf"^struct {name} \{{\n.*?^\}};\n", source, re.M | re.S)
                  for name in ("ModeGuard", "DisplayWatchGuard")]
        self.assertTrue(all(guards))
        parts = [g.group(0) for g in guards] + [function(source, name) for name in FUNCTIONS]
        # what the add-on gets, from its first wrapper to the end of the table
        entry = (KEXT / "malum_pi5_entry.cpp").read_text(encoding="utf-8")
        entry = entry[entry.index("static int addon_view("):entry.index("static void start_addon()")]
        with tempfile.TemporaryDirectory() as work:
            subprocess.run([sys.executable, KEXT / "gen_vma2_kpi.py", "--synthetic", "--out-dir", work], check=True)
            host = "\n".join(parts).replace("dsb sy", "")  # an Arm instruction
            (Path(work) / "addon_hold.inc").write_text(host, encoding="utf-8")
            (Path(work) / "addon_entry.inc").write_text(entry, encoding="utf-8")
            exe = Path(work) / "addon_hold"
            subprocess.run(["clang++", "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror", "-I", KEXT, "-I", work,
                            ROOT / "tests/drivers/addon_hold_driver.cpp", "-o", exe], check=True)
            subprocess.run([exe], check=True)


if __name__ == "__main__":
    unittest.main()
