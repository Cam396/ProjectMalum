#!/usr/bin/env python3
"""scripts/trust_diff.py on synthetic images."""
import gzip
import io
import struct
import sys
import tempfile
import unittest
from contextlib import redirect_stderr, redirect_stdout
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "scripts"))
import trust_diff  # noqa: E402


def cache(hashes, count=None):
    records = b"".join(bytes([h]) * 20 + b"\2\0\0\0" for h in hashes)
    n = len(hashes) if count is None else count
    return struct.pack("<III", 1, 8, 2) + bytes(16) + struct.pack("<I", n) + records


class TrustDiff(unittest.TestCase):
    def run_main(self, old, new):
        with tempfile.TemporaryDirectory() as td:
            paths = [Path(td) / "old", Path(td) / "new"]
            for path, data in zip(paths, (old, new)):
                path.write_bytes(data)
            out = io.StringIO()
            with redirect_stdout(out), redirect_stderr(out):
                rc = trust_diff.main(["trust_diff.py", *map(str, paths)])
        return rc, out.getvalue()

    def test_reports_a_dropped_signature(self):
        rc, out = self.run_main(b"pad" + cache([1, 2, 3]) + b"tail", b"padding" + cache([1, 3, 4, 5]))
        self.assertEqual(rc, 1)
        self.assertIn("old 3 signatures, new 4", out)
        self.assertIn("missing from new: 1\n  " + "02" * 20, out)
        self.assertIn("only in new: 2", out)

    def test_additions_alone_are_fine(self):
        self.assertEqual(self.run_main(cache([1]), cache([1, 2]))[0], 0)

    def test_takes_the_largest_valid_cache(self):
        noise = cache([9]) + cache([3, 1, 2, 4]) + cache([1, 2], count=1 << 30)  # small, unsorted, past the end
        self.assertEqual(trust_diff.trusted(noise + cache([1, 2])), {"01" * 20, "02" * 20})

    def test_reads_a_compressed_image(self):
        self.assertEqual(trust_diff.trusted(gzip.compress(b"pad" + cache([1, 2]))), {"01" * 20, "02" * 20})

    def test_no_cache_is_an_error(self):
        self.assertEqual(self.run_main(cache([1]), b"nothing here")[0], 2)
        self.assertEqual(self.run_main(cache([1]), struct.pack("<III", 1, 8, 2))[0], 2)


if __name__ == "__main__":
    unittest.main()
