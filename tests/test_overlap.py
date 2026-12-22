"""The waits of a command buffer that -commit did not wait for (malum-metal/rv_overlap.h)."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


class OverlapTest(unittest.TestCase):
    def test_waits(self):
        compiler = shutil.which("clang") or shutil.which("cc")
        if not compiler:
            self.skipTest("needs a C compiler")
        with tempfile.TemporaryDirectory() as tmp:
            out = f"{tmp}/overlap"
            command = [compiler, "-std=gnu11", "-Wall", "-Werror", "-pthread", "-I", str(ROOT / "malum-metal")]
            subprocess.run([*command, str(ROOT / "tests" / "overlap_driver.c"), "-o", out], check=True)
            run = subprocess.run([out], capture_output=True, text=True, timeout=60)
            self.assertEqual(run.returncode, 0, run.stderr)


if __name__ == "__main__":
    unittest.main()
