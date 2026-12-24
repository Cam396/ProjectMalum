"""Ethernet finds its PHY at the address each board uses."""

import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

from test_eth_updown import KEXT, TESTS, cut


class TestEthPhy(unittest.TestCase):
    source = (KEXT / "eth_rp1_macb.cpp").read_text()

    def test_finds_the_phy(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        registers = re.findall(r"^inline constexpr uint32_t kReg(?:Nsr|Man)\s.*\n", self.source, re.M)
        code = "".join(cut(self.source, f) for f in ["bool mdio_wait_idle(", "int mdio_read(", "bool find_phy("])
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "eth_phy_types.inc").write_text("".join(registers))
            (Path(tmp) / "eth_phy.inc").write_text(code)
            exe = Path(tmp) / "eth_phy_driver"
            subprocess.run(
                [cxx, "-std=c++20", "-O1", "-Wall", "-Wextra", "-Werror", "-I", tmp,
                 TESTS / "eth_phy_driver.cpp", "-o", exe],
                check=True,
            )
            subprocess.run([exe], check=True)

    def test_uses_only_the_found_address(self):
        """Every other access to the PHY goes to the address that find_phy() found."""
        rest = self.source.replace(cut(self.source, "bool find_phy("), "")
        addresses = re.findall(r"\bmdio_(?:read|write)\(([^,()]+),", rest)
        self.assertEqual({a for a in addresses if not a.startswith("uint32_t")}, {"g_drv->phy_addr"})


if __name__ == "__main__":
    unittest.main()
