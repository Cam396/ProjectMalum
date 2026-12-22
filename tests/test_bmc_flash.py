"""pi5_flash_apfs_to_sd.py against a fake control port: what it checks before it wipes the card."""

import contextlib
import importlib.util
import io
import json
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

HOST_DIR = Path(__file__).resolve().parents[1] / "malum-bmc" / "host"
spec = importlib.util.spec_from_file_location("bmc_flash", HOST_DIR / "pi5_flash_apfs_to_sd.py")
flash = importlib.util.module_from_spec(spec)
spec.loader.exec_module(flash)

REPORT = {"verified": True, "missing_count": 0, "mismatch_count": 0, "pi5_file_count": 1000,
          "pi5_hashed_count": 1000, "total_bytes": 1}


class Wiped(Exception):
    pass


class TestBeforeTheWipe(unittest.TestCase):
    def run_main(self, sectors: int, mounts: str) -> None:
        def pi5_exec(cmd: str, timeout: int = 120) -> str:
            if "--discard" in cmd:
                raise Wiped
            if cmd == "cat /proc/mounts":
                return mounts
            return f"{sectors}\n"

        with tempfile.TemporaryDirectory() as tmp:
            report, image, writer = (Path(tmp, n) for n in ("r.json", "disk.img", "sw"))
            report.write_text(json.dumps(REPORT))
            image.write_bytes(bytes(4096))
            writer.write_bytes(b"elf")
            argv = ["x", "--verify-report", str(report), "--image", str(image), "--sparse-writer-bin", str(writer)]
            with mock.patch.object(sys, "argv", argv), mock.patch.object(flash, "pi5_exec", pi5_exec), \
                    contextlib.redirect_stdout(io.StringIO()):
                flash.main()

    def test_an_image_larger_than_the_card_is_not_started(self) -> None:
        with self.assertRaisesRegex(SystemExit, "larger than the card"):
            self.run_main(7, "")

    def test_a_card_that_stayed_mounted_is_not_wiped(self) -> None:
        with self.assertRaisesRegex(SystemExit, "still mounted"):
            self.run_main(8, "/dev/mmcblk0p1 /mnt/sd vfat rw 0 0\n")

    def test_a_fitting_image_goes_ahead(self) -> None:
        with self.assertRaises(Wiped):
            self.run_main(8, "tmpfs /tmp tmpfs rw 0 0\n")


class TestControlPort(unittest.TestCase):
    def test_a_dropped_connection_is_an_error(self) -> None:
        sock = mock.Mock()
        sock.recv.side_effect = [b"half an ans", b""]
        with mock.patch.object(flash.socket, "create_connection", return_value=sock), \
                self.assertRaisesRegex(RuntimeError, "closed before"):
            flash.pi5_exec("sync")


if __name__ == "__main__":
    unittest.main()
