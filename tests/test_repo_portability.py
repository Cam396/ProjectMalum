#!/usr/bin/env python3
"""Host-side portability, syntax, and repository hygiene checks."""
from __future__ import annotations

import py_compile
import re
import subprocess
import sys
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent

ACTIVE_PY_DIRS = (
    "malum-kext",
    "malum-xlate",
    "malum-metal",
    "malum-air2v3d",
    "malum-bmc",
    "scripts",
    "tests",
)


class TestRepoPortability(unittest.TestCase):
    def test_active_python_files_compile(self) -> None:
        checked = 0
        for dname in ACTIVE_PY_DIRS:
            root = REPO_ROOT / dname
            if not root.is_dir():
                continue
            for pyfile in sorted(root.rglob("*.py")):
                py_compile.compile(str(pyfile), doraise=True)
                checked += 1
        self.assertGreater(checked, 10)

    def test_audit_repo_passes(self) -> None:
        proc = subprocess.run(
            [sys.executable, str(REPO_ROOT / "scripts" / "audit_repo.py")],
            cwd=REPO_ROOT,
            capture_output=True,
            text=True,
            check=False,
        )
        self.assertEqual(proc.returncode, 0, proc.stdout + proc.stderr)

    def test_air2v3d_tests_do_not_use_ndebug_assert(self) -> None:
        test_cpp = (REPO_ROOT / "malum-air2v3d" / "tests" / "test_air2v3d.cpp").read_text()
        self.assertIn("MALUM_CHECK", test_cpp)
        self.assertIsNone(re.search(r"\bassert\s*\(", test_cpp))


if __name__ == "__main__":
    unittest.main()
