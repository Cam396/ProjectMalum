#!/usr/bin/env python3
"""Unit tests for malum-kext/gen_vma2_kpi.py and synthetic-KPI safety guards."""
from __future__ import annotations

import re
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT / "malum-kext"))

import gen_vma2_kpi  # noqa: E402


class TestGenVma2Kpi(unittest.TestCase):
    def test_synthetic_mode_emits_all_required_kpis_and_slots(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            out_dir = Path(td)
            proc = subprocess.run(
                [
                    sys.executable,
                    str(REPO_ROOT / "malum-kext" / "gen_vma2_kpi.py"),
                    "--synthetic",
                    "--out-dir",
                    str(out_dir),
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)

            ld_path = out_dir / "vma2_kpi_addrs.ld"
            hpp_path = out_dir / "vma2_kpi_slots.hpp"
            self.assertTrue(ld_path.is_file())
            self.assertTrue(hpp_path.is_file())

            ld_text = ld_path.read_text()
            self.assertIn("MALUM_SYNTHETIC_KPI_DO_NOT_DEPLOY", ld_text)
            for alias, _sym in gen_vma2_kpi.REQUIRED_KPIS:
                pattern = rf"PROVIDE\({re.escape(alias)}\s*=\s*0x[0-9a-fA-F]+\);"
                self.assertRegex(ld_text, pattern, f"Missing synthetic KPI symbol {alias}")

            hpp_text = hpp_path.read_text()
            self.assertIn("inline constexpr bool kMalumSyntheticKpiBuild = true;", hpp_text)
            for slot_name in (
                "kSlotMetaClassAlloc",
                "kSlotStart",
                "kSlotUCExternalMethod",
                "kSlotBlkDoAsyncReadWrite",
                "kSlotEthGetIfnet",
                "kSlotMfbDisplayWidth",
                "kSlotHidNewReportDescriptor",
            ):
                self.assertIn(f"inline constexpr uint32_t {slot_name} =", hpp_text)

    def test_missing_kernelcache_fails_cleanly(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            out_dir = Path(td)
            proc = subprocess.run(
                [
                    sys.executable,
                    str(REPO_ROOT / "malum-kext" / "gen_vma2_kpi.py"),
                    "--kc",
                    str(out_dir / "does_not_exist.img"),
                    "--out-dir",
                    str(out_dir),
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertNotEqual(proc.returncode, 0)

    def test_build_malum_kext_rejects_deployable_synthetic_build(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            proc = subprocess.run(
                [
                    sys.executable,
                    str(REPO_ROOT / "malum-kext" / "build_malum_kext.py"),
                    "--synthetic-kpi",
                    "--build-dir",
                    td,
                ],
                capture_output=True,
                text=True,
                check=False,
            )
            self.assertNotEqual(proc.returncode, 0)
            self.assertIn("--compile-only", proc.stderr)


if __name__ == "__main__":
    unittest.main()
