"""build_nvme_image.py must not leave images attached when a step fails (macOS tools are mocked)."""

import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "malum-xlate"))

import build_nvme_image as bni  # noqa: E402


class TestDetach(unittest.TestCase):
    def test_a_failed_partitioning_detaches_both_images(self) -> None:
        detached = []

        def run(*cmd: str) -> str:
            if cmd[:2] == ("hdiutil", "detach"):
                detached.append(cmd[2])
            if cmd[:2] == ("diskutil", "partitionDisk"):
                raise RuntimeError("boom")
            return ""

        with tempfile.TemporaryDirectory() as tmp:
            for name in (bni.OS_DMG, bni.SYSTEMOS_DMG, bni.APPOS_DMG):
                Path(tmp, name).write_bytes(b"x")
            argv = ["x", "--rootfs-dir", tmp, "--out", str(Path(tmp, "out.img"))]
            attached = iter(["disk-os", "disk-out"])
            with mock.patch.object(sys, "argv", argv), mock.patch.object(sys, "platform", "darwin"), \
                    mock.patch.object(bni.os, "geteuid", lambda: 0), mock.patch.object(bni, "build_apfs_grow"), \
                    mock.patch.object(bni, "attach", lambda *a: next(attached)), \
                    mock.patch.object(bni, "whole_disk", lambda ents: ents), mock.patch.object(bni, "run", run), \
                    mock.patch.object(bni, "apfs_partition", lambda d: d + "s2"), \
                    mock.patch.object(bni, "plist", lambda *a: {"TotalSize": 1 << 30}), \
                    self.assertRaisesRegex(RuntimeError, "boom"):
                bni.main()
        self.assertEqual(sorted(detached), ["disk-os", "disk-out"])


if __name__ == "__main__":
    unittest.main()
