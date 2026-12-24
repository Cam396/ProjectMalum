"""NVMe requests must stay whole on the Pi, whose PCIe doesn't see the CPU's cache (nvme_cache_driver.cpp)."""

import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TESTS = Path(__file__).resolve().parent
KEXT = TESTS.parent / "malum-kext"
UNALIGNED = "    if ((mapping.va & (is_write ? 3u : 63u)) != 0u) return kIOReturnNoMemory;\n"
BEFORE = "        mapping.sync(next * sb, cnt * sb);\n"
AFTER = "        if (!is_write) mapping.sync(win_blk[k] * sb, win_cnt[k] * sb);\n"
AWAIT = "        bool ok = await_io(d, win_slot[k], 5000000ULL);\n"


def cut(source, start, end="\n}\n"):
    """The text from start up to and including the next end."""
    at = source.index(start)
    return source[at:source.index(end, at) + len(end)]


class TestNvmeCache(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.cxx = shutil.which("clang++") or shutil.which("g++")
        if not cls.cxx:
            raise unittest.SkipTest("no host C++ compiler")
        source = (KEXT / "nvme_bcm2712.cpp").read_text()
        at = source.index("IOReturn direct_rw(")
        cls.path = (cut(source, "struct BufferMapping {", "\n};\n") + cut(source, "bool start_rw(")
                    + source[at:source.index("IOReturn blk_doAsyncReadWrite(")]
                    + cut(source, "IOReturn blk_doAsyncReadWrite("))

    def result(self, text):
        with tempfile.TemporaryDirectory() as tmp:
            subprocess.run([sys.executable, KEXT / "gen_vma2_kpi.py", "--synthetic", "--out-dir", tmp],
                           check=True, capture_output=True)
            (Path(tmp) / "nvme_request.inc").write_text(text)
            exe = Path(tmp) / "nvme_cache_driver"
            subprocess.run([self.cxx, "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror", "-I", tmp, "-I", KEXT,
                            TESTS / "nvme_cache_driver.cpp", "-o", exe], check=True)
            return subprocess.run([exe], capture_output=True, text=True, timeout=300)

    def changed(self, *changes):
        text = self.path
        for old, new in changes:
            self.assertEqual(text.count(old), 1, old)
            text = text.replace(old, new)
        return self.result(text)

    def test_data_stays_whole(self):
        done = self.result(self.path)
        self.assertEqual(done.returncode, 0, done.stderr)

    def test_the_model_finds_each_mistake(self):
        mistakes = {
            "a read into a buffer that shares a line with other data": [(UNALIGNED, UNALIGNED.replace("63u", "3u"))],
            "a write from an address the drive can't take": [(UNALIGNED, UNALIGNED.replace("3u : 63u", "0u : 63u"))],
            "nothing cleaned before a command": [(BEFORE, "")],
            "nothing invalidated after a read": [(AFTER, "")],
            "invalidated while the drive still writes": [(AFTER, ""), (AWAIT, AFTER + AWAIT)],
            "only part of a command cleaned": [(BEFORE, BEFORE.replace("cnt * sb", "cnt * sb - 64u"))],
            "the next command's bytes cleaned": [(BEFORE, BEFORE.replace("next * sb", "(next + cnt) * sb"))],
        }
        for name, changes in mistakes.items():
            with self.subTest(name):
                done = self.changed(*changes)
                self.assertEqual(done.returncode, 1, done.stderr)
                self.assertIn("FAIL line", done.stderr)


if __name__ == "__main__":
    unittest.main()
