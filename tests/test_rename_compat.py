"""What still has to understand the names used before everything was called Malum."""
from __future__ import annotations

import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "scripts"))

import boot_timeline  # noqa: E402

OLD = "Ravyn"  # pre-rename
CLEANUP = ROOT / "scripts/malum-rename-cleanup.sh"


class OldLogs(unittest.TestCase):
    def test_old_and_new_tags_give_the_same_timeline(self) -> None:
        new = ("[MALUM-PI5] Boot timings (ms): sd=120 nvme=300\n[MALUM-V3D] TFU ok 1f=10us 8f=20us\n"
               "[MALUM-ETH] Link UP: 1000 Mbps\n")
        old = new.replace("[MALUM-", f"[{OLD.upper()}-")
        self.assertEqual(boot_timeline.parse_uart_text(old), boot_timeline.parse_uart_text(new))


class Cleanup(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name) / "root"
        self.bin = Path(tmp.name) / "bin"
        self.plugins = self.root / "Library/GPUBundles"
        for d in (self.plugins, self.bin, self.root / "usr/local/bin"):
            d.mkdir(parents=True)
        (self.plugins / f"{OLD}V3DMetal.bundle").mkdir()
        self.stub("pgrep", "echo 1")
        self.pair("MalumV3DMetal", "MalumV3DMetal")

    def stub(self, name: str, body: str) -> None:
        (self.bin / name).write_text(f"#!/bin/sh\n{body}\n")
        (self.bin / name).chmod(0o755)

    def pair(self, kernel: str, mapped: str) -> None:
        self.stub("ioreg", f"""echo '    "MetalPluginName" = "{kernel}"'""")
        # as long as the real output, so a reader that stops early is noticed
        self.stub("vmmap", f"echo /Library/GPUBundles/{mapped}.bundle/Contents/MacOS/{mapped}; seq 100000")

    def run_it(self, *args: str) -> tuple[int, str]:
        env = dict(os.environ, MALUM_TEST_ROOT=str(self.root), MALUM_TEST_PATH=f"{self.bin}:/usr/bin:/bin")
        r = subprocess.run(["bash", str(CLEANUP), *args], env=env, capture_output=True, text=True)
        return r.returncode, r.stdout + r.stderr

    def old_bundle(self) -> bool:
        return (self.plugins / f"{OLD}V3DMetal.bundle").exists()

    def test_old_kernel_changes_nothing(self) -> None:
        (self.plugins / "MalumV3DMetal.bundle").mkdir()
        self.pair(f"{OLD}V3DMetal", f"{OLD}V3DMetal")
        self.assertEqual(self.run_it("-f")[0], 1)
        self.assertTrue(self.old_bundle())

    def test_missing_new_bundle_changes_nothing(self) -> None:
        code, out = self.run_it("-f")
        self.assertEqual(code, 1)
        self.assertIn("Copy the one built with this image", out)
        self.assertTrue(self.old_bundle())

    def test_new_bundle_on_the_system_volume_counts(self) -> None:
        (self.root / "System/Library/Extensions/MalumV3DMetal.bundle").mkdir(parents=True)
        self.assertEqual(self.run_it("-f")[0], 0)
        self.assertFalse(self.old_bundle())

    def test_new_bundle_not_in_use_changes_nothing(self) -> None:
        (self.plugins / "MalumV3DMetal.bundle").mkdir()
        self.pair("MalumV3DMetal", f"{OLD}V3DMetal")
        self.assertEqual(self.run_it("-f")[0], 1)
        self.assertTrue(self.old_bundle())

    def test_report_then_remove(self) -> None:
        (self.plugins / "MalumV3DMetal.bundle").mkdir()
        (self.root / "usr/local/bin/malum-wifi").write_bytes(f"\0{OLD}Pi5WiFi\0".encode())
        code, out = self.run_it()
        self.assertEqual(code, 0, out)
        self.assertIn("old: /Library/GPUBundles", out)
        self.assertIn("old tool: /usr/local/bin/malum-wifi", out)
        self.assertTrue(self.old_bundle())
        self.assertEqual(self.run_it("-f")[0], 0)
        self.assertFalse(self.old_bundle())
        self.assertTrue((self.plugins / "MalumV3DMetal.bundle").exists())
        (self.root / "usr/local/bin/malum-wifi").unlink()
        self.assertIn("Nothing is left", self.run_it()[1])


if __name__ == "__main__":
    unittest.main()
