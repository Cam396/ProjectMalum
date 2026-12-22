"""boot_timeline.py with a bench hook file that stayed empty."""

import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))

import boot_timeline  # noqa: E402


class TestEmptyHookFile(unittest.TestCase):
    def test_it_is_ignored(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            Path(tmp, "desk-1-m0_start.txt").write_text("")
            report: dict = {}
            boot_timeline.attach_paired_bench_metadata(report, Path(tmp, "desk-uart-1.log"))
        self.assertEqual(report, {})


if __name__ == "__main__":
    unittest.main()
