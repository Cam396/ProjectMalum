#!/usr/bin/env python3
"""Deterministic host unit tests for Milestone M0 Mesa canary scripts and harness."""
from __future__ import annotations

import json
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
sys.path.insert(0, str(REPO_ROOT / "scripts"))

import canary_m0_harness as harness  # noqa: E402

BUILD_MESA_SH = REPO_ROOT / "scripts" / "build_mesa.sh"
PIN_FILE = REPO_ROOT / "malum-metal" / "drm-xnu" / "MESA_CANARY_SHA"
SUBPROCESS_TIMEOUT = 30


def _write_p6_ppm(path: Path, width: int, height: int, rgb: bytes) -> None:
    header = f"P6\n{width} {height}\n255\n".encode("ascii")
    path.write_bytes(header + rgb)


class TestBuildMesaScript(unittest.TestCase):
    def test_print_pin_matches_pin_file(self) -> None:
        expected = PIN_FILE.read_text(encoding="utf-8").strip()
        proc = subprocess.run(
            ["bash", str(BUILD_MESA_SH), "--print-pin"],
            capture_output=True,
            text=True,
            timeout=SUBPROCESS_TIMEOUT,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(proc.stdout.strip(), expected)
        self.assertTrue(harness.validate_sha40(expected))

    def test_rejects_floating_and_short_refs(self) -> None:
        for bad in ("main", "HEAD", "origin/main", "5cc15586", "Z" * 40, ""):
            with self.subTest(bad_sha=bad):
                proc = subprocess.run(
                    ["bash", str(BUILD_MESA_SH), "--sha", bad, "--dry-run"],
                    capture_output=True,
                    text=True,
                    timeout=SUBPROCESS_TIMEOUT,
                )
                self.assertNotEqual(proc.returncode, 0)
                self.assertIn("ERROR:", proc.stderr)

    def test_dry_run_lists_pinned_sha_and_ordered_patches(self) -> None:
        expected = PIN_FILE.read_text(encoding="utf-8").strip()
        proc = subprocess.run(
            ["bash", str(BUILD_MESA_SH), "--sha", expected, "--dry-run"],
            capture_output=True,
            text=True,
            timeout=SUBPROCESS_TIMEOUT,
        )
        self.assertEqual(proc.returncode, 0, proc.stderr)
        lines = proc.stdout.splitlines()
        self.assertIn(f"MESA_SHA={expected}", lines)
        self.assertIn("PATCH_COUNT=5", lines)
        self.assertIn("PATCH=0001-v3d-macos-map-bos-through-libdrm-xnu.patch", lines)
        self.assertIn("PATCH=0005-v3d-speed-up-large-shader-compilation.patch", lines)

    def test_check_patches_against_synthetic_git_repo(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = Path(tmp)
            mesa_repo = tmp_path / "mesa-synth"
            mesa_repo.mkdir()
            patches_dir = tmp_path / "patches"
            patches_dir.mkdir()

            def git(*args: str) -> str:
                out = subprocess.check_output(
                    ["git", "-C", str(mesa_repo), *args],
                    text=True,
                    timeout=SUBPROCESS_TIMEOUT,
                )
                return out.strip()

            git("init", "-q")
            git("config", "user.name", "test")
            git("config", "user.email", "test@example.com")
            (mesa_repo / "sample.c").write_text("int x = 1;\n", encoding="utf-8")
            git("add", "sample.c")
            git("commit", "-q", "-m", "base")
            pin_sha = git("rev-parse", "HEAD")

            good_patch = patches_dir / "0001-good.patch"
            good_patch.write_text(
                "--- a/sample.c\n"
                "+++ b/sample.c\n"
                "@@ -1 +1 @@\n"
                "-int x = 1;\n"
                "+int x = 2;\n",
                encoding="utf-8",
            )

            ok_proc = subprocess.run(
                [
                    "bash",
                    str(BUILD_MESA_SH),
                    "--sha",
                    pin_sha,
                    "--mesa-src",
                    str(mesa_repo),
                    "--patches-dir",
                    str(patches_dir),
                    "--check-patches",
                ],
                capture_output=True,
                text=True,
                timeout=SUBPROCESS_TIMEOUT,
            )
            self.assertEqual(ok_proc.returncode, 0, ok_proc.stderr)
            self.assertIn("[PATCH OK] 0001-good.patch", ok_proc.stdout)

            bad_patch = patches_dir / "0002-bad.patch"
            bad_patch.write_text(
                "--- a/sample.c\n"
                "+++ b/sample.c\n"
                "@@ -1 +1 @@\n"
                "-int does_not_exist = 99;\n"
                "+int does_not_exist = 100;\n",
                encoding="utf-8",
            )
            fail_proc = subprocess.run(
                [
                    "bash",
                    str(BUILD_MESA_SH),
                    "--sha",
                    pin_sha,
                    "--mesa-src",
                    str(mesa_repo),
                    "--patches-dir",
                    str(patches_dir),
                    "--check-patches",
                ],
                capture_output=True,
                text=True,
                timeout=SUBPROCESS_TIMEOUT,
            )
            self.assertNotEqual(fail_proc.returncode, 0)
            self.assertIn("patch failed to apply cleanly", fail_proc.stderr)


class TestCanaryM0Harness(unittest.TestCase):
    def test_validate_pin_passes_on_repo(self) -> None:
        res = harness.validate_pin_tree(REPO_ROOT)
        self.assertTrue(res.ok, res.errors)
        self.assertEqual(res.patch_count, 5)
        self.assertTrue(harness.validate_sha40(res.pin))

    def test_validate_pin_catches_floating_pin_and_missing_doc_ref(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "malum-metal" / "drm-xnu" / "mesa-patches").mkdir(parents=True)
            (root / "docs").mkdir(parents=True)
            (root / "malum-metal" / "drm-xnu" / "MESA_CANARY_SHA").write_text("main\n", encoding="utf-8")
            res = harness.validate_pin_tree(root)
            self.assertFalse(res.ok)
            self.assertTrue(any("invalid Mesa pin" in e for e in res.errors))

            valid_sha = "a" * 40
            (root / "malum-metal" / "drm-xnu" / "MESA_CANARY_SHA").write_text(valid_sha + "\n", encoding="utf-8")
            (root / "malum-metal" / "drm-xnu" / "mesa-patches" / "0001-x.patch").write_text(
                "--- a/f\n+++ b/f\n@@ -1 +1 @@\n-a\n+b\n", encoding="utf-8"
            )
            (root / "docs" / "MESA_BUMP.md").write_text("no sha here\n", encoding="utf-8")
            (root / "docs" / "MESA_CANARY.md").write_text(valid_sha + "\n", encoding="utf-8")
            res2 = harness.validate_pin_tree(root)
            self.assertFalse(res2.ok)
            self.assertTrue(any("docs/MESA_BUMP.md" in e for e in res2.errors))

    def test_compile_budget_pass_and_regression(self) -> None:
        before = {"shaders": {"PRGBA_Xghfc": 121800.0, "blur_frag": 420.0}}
        after_good = {"shaders": {"PRGBA_Xghfc": 1450.0, "blur_frag": 380.0}}
        res = harness.evaluate_compile_budget(before, after_good, max_stall_ms=2000.0)
        self.assertTrue(res.ok, res.errors)
        self.assertGreater(res.speedup or 0.0, 50.0)
        self.assertEqual(res.max_after_shader, "PRGBA_Xghfc")

        after_stall = {"shaders": {"PRGBA_Xghfc": 2500.0, "blur_frag": 380.0}}
        res_stall = harness.evaluate_compile_budget(before, after_stall, max_stall_ms=2000.0)
        self.assertFalse(res_stall.ok)
        self.assertTrue(any("exceeds stall threshold" in e for e in res_stall.errors))

        after_reg = {"shaders": {"PRGBA_Xghfc": 1450.0, "blur_frag": 500.0}}
        res_reg = harness.evaluate_compile_budget(before, after_reg, max_regression_pct=5.0)
        self.assertFalse(res_reg.ok)
        self.assertEqual(len(res_reg.regressions), 1)

    def test_screenshot_comparison_identical_diff_and_dimension_mismatch(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            t = Path(tmp)
            a = t / "a.ppm"
            b = t / "b.ppm"
            c = t / "c.ppm"
            d = t / "d.ppm"

            px = bytes([10, 20, 30, 40, 50, 60, 70, 80, 90, 100, 110, 120])
            _write_p6_ppm(a, 2, 2, px)
            _write_p6_ppm(b, 2, 2, px)
            px_diff = bytearray(px)
            px_diff[3] += 1
            _write_p6_ppm(c, 2, 2, bytes(px_diff))
            _write_p6_ppm(d, 1, 2, px[:6])

            same = harness.compare_ppm_screenshots(a, b)
            self.assertTrue(same.ok)
            self.assertTrue(same.identical)
            self.assertEqual(same.max_channel_diff, 0)

            diff = harness.compare_ppm_screenshots(a, c)
            self.assertFalse(diff.ok)
            self.assertFalse(diff.identical)
            self.assertEqual(diff.differing_pixels, 1)
            self.assertEqual(diff.max_channel_diff, 1)

            mismatch = harness.compare_ppm_screenshots(a, d)
            self.assertFalse(mismatch.ok)
            self.assertTrue(any("dimensions differ" in e for e in mismatch.errors))

    def test_gate_evaluation_not_done_first_and_pass(self) -> None:
        pin = PIN_FILE.read_text(encoding="utf-8").strip()
        partial = {
            "mesa_sha": pin,
            "mesa_build_passed": True,
            "gallium_tri_passed": None,
            "gallium_tri_passed_reason": "pending Pi 5 run",
            "gpu_test_passed": None,
            "desktop_pixel_identical": None,
            "compile_time_reported": None,
        }
        ev_partial = harness.evaluate_m0_gate(partial)
        self.assertEqual(ev_partial.status, "INCOMPLETE")
        md = harness.format_gate_markdown(ev_partial)
        self.assertLess(md.index("## NOT DONE"), md.index("## COMPLETED"))

        full_pass = {
            "mesa_sha": pin,
            "mesa_build_passed": True,
            "gallium_tri_passed": True,
            "gpu_test_passed": True,
            "desktop_pixel_identical": True,
            "compile_time_reported": True,
        }
        ev_pass = harness.evaluate_m0_gate(full_pass)
        self.assertEqual(ev_pass.status, "PASS")

        with tempfile.TemporaryDirectory() as tmp:
            mf = Path(tmp) / "gate.json"
            mf.write_text(json.dumps(full_pass), encoding="utf-8")
            proc = subprocess.run(
                [sys.executable, str(REPO_ROOT / "scripts" / "canary_m0_harness.py"), "check-gate", "--manifest", str(mf)],
                capture_output=True,
                text=True,
                timeout=SUBPROCESS_TIMEOUT,
            )
            self.assertEqual(proc.returncode, 0, proc.stderr)
            self.assertIn("Milestone M0 Gate Report (`PASS`)", proc.stdout)


if __name__ == "__main__":
    unittest.main()
