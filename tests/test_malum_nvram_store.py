"""scripts/malum-nvram-store.sh on a folder, and with a fake diskutil for the search on the Pi."""

import os
import subprocess
import tempfile
import unittest
from pathlib import Path

SCRIPT = Path(__file__).resolve().parents[1] / "scripts/malum-nvram-store.sh"

DISKUTIL = """#!/bin/sh
echo "$@" >> "$FAKE/log"
case "$*" in
  "info /") echo "   APFS Physical Store:       disk9s2" ;;
  "list disk9") printf '%s\\n' "   #:  TYPE NAME  SIZE  IDENTIFIER" "   0: GUID_partition_scheme  *64.0 GB  disk9" \\
      "   1:  EFI BOOT  500 MB  disk9s1" "   2:  Apple_APFS Container disk3  63 GB  disk9s2" ;;
  "info disk9s1") [ -e "$FAKE/mounted" ] && echo "   Mount Point:   $FAKE/boot" || echo "   Mounted: No" ;;
  "mount disk9s1") touch "$FAKE/mounted" ;;
  "unmount disk9s1") rm "$FAKE/mounted" ;;
  *) exit 1 ;;
esac
"""


class NvramStoreScript(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.dir = Path(tmp.name)
        self.boot = self.dir / "boot"
        self.boot.mkdir()
        (self.boot / "config.txt").write_text("")
        self.file = self.boot / "PI5NVRAM.BIN"
        bin_dir = self.dir / "bin"
        bin_dir.mkdir()
        for name, text in (("diskutil", DISKUTIL), ("id", "#!/bin/sh\necho ${FAKE_UID:-0}\n")):
            (bin_dir / name).write_text(text)
            (bin_dir / name).chmod(0o755)
        self.env = dict(os.environ, PATH=f"{bin_dir}:{os.environ['PATH']}", FAKE=str(self.dir))

    def run_script(self, *args, **env):
        return subprocess.run(["bash", SCRIPT, *map(str, args)], capture_output=True, text=True,
                              env=dict(self.env, **env))

    def test_creates_once_and_keeps_contents(self):
        self.assertEqual(self.run_script(self.boot).returncode, 0)
        self.assertEqual(self.file.read_bytes(), bytes(65536))
        self.file.write_bytes(b"x" * 65536)
        r = self.run_script(self.boot)
        self.assertIn("already there", r.stdout)
        self.assertEqual(self.file.read_bytes(), b"x" * 65536)
        inode = self.file.stat().st_ino
        self.assertEqual(self.run_script("--reset", self.boot).returncode, 0)
        self.assertEqual((self.file.read_bytes(), self.file.stat().st_ino), (bytes(65536), inode))

    def test_refuses(self):
        self.file.write_bytes(b"short")
        for args in ((self.boot,), ("--reset", self.boot), (self.dir,), ("--bogus",), (self.boot, self.boot)):
            self.assertNotEqual(self.run_script(*args).returncode, 0, args)
        self.assertEqual(self.file.read_bytes(), b"short")

    def test_finds_mounts_and_unmounts_the_startup_disks_boot_partition(self):
        self.assertEqual(self.run_script().returncode, 0)
        self.assertEqual(self.file.stat().st_size, 65536)
        self.assertEqual((self.dir / "log").read_text().split("\n")[-2], "unmount disk9s1")
        self.assertFalse((self.dir / "mounted").exists())
        r = self.run_script(FAKE_UID="501")
        self.assertIn("sudo", r.stderr)
        self.assertNotEqual(r.returncode, 0)
        (self.dir / "mounted").touch()  # already mounted: used as is and left mounted
        self.assertEqual(self.run_script(FAKE_UID="501").returncode, 0)
        self.assertTrue((self.dir / "mounted").exists())


if __name__ == "__main__":
    unittest.main()
