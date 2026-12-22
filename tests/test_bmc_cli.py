"""malum-bmc/host: TFTP paths and the pico_pi5_bmc.py command line."""

import importlib.util
import tempfile
import unittest
from pathlib import Path

HOST_DIR = Path(__file__).resolve().parents[1] / "malum-bmc" / "host"


def _load(name: str):
    spec = importlib.util.spec_from_file_location(f"bmc_cli_{name}", HOST_DIR / f"{name}.py")
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


class TestTftpPaths(unittest.TestCase):
    def test_drive_paths_are_not_served(self) -> None:
        tftp = _load("pi5_tftp_server")
        with tempfile.TemporaryDirectory() as tmp:
            Path(tmp, "C:").mkdir()
            Path(tmp, "C:", "secret").write_bytes(b"x")
            Path(tmp, "config.txt").write_bytes(b"x")
            for name in ("C:/secret", "12345678/C:/secret"):
                self.assertIsNone(tftp.resolve_file(Path(tmp), name), name)
            self.assertIsNotNone(tftp.resolve_file(Path(tmp), "12345678/config.txt"))


if __name__ == "__main__":
    unittest.main()
