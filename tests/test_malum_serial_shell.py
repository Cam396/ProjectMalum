#!/usr/bin/env python3
"""Host-side tests for scripts/malum-serial-shell.sh (macOS tools are stubbed)."""
from __future__ import annotations

import os
import plistlib
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

SCRIPT = Path(__file__).resolve().parent.parent / "scripts/malum-serial-shell.sh"
LABEL = "com.ravyn.serialconsole"
JOB = {"Label": LABEL, "ProgramArguments": ["/bin/sh", "-i"], "RunAtLoad": True, "KeepAlive": True,
       "StandardInPath": "/dev/console", "StandardOutPath": "/dev/console", "StandardErrorPath": "/dev/console"}
PLUTIL = f"""#!{sys.executable}
import os, plistlib, sys
args, path = sys.argv[1:], sys.argv[-1]
with open(path, "rb") as f:
    try:
        job = plistlib.load(f)
    except Exception:
        sys.exit(1)
if args[0] == "-extract":
    if args[1] not in job:
        sys.exit(1)
    print(job[args[1]])
elif args[0] == "-replace":
    if os.environ.get("BREAK") == "replace":
        open(path, "w").write("garbage")
        sys.exit(0)
    job[args[1]] = int(args[3])
    with open(path, "wb") as f:
        plistlib.dump(job, f)
"""
LAUNCHCTL = """#!/usr/bin/env bash
echo "$*" >> "$LOG"
if [ "$1" = bootstrap ] && [ ! -e "$LOG.tried" ]; then touch "$LOG.tried"; exit 5; fi  # still stopping
"""


class TestMalumSerialShell(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.tmp = Path(tmp.name)
        self.plist, self.state, self.log = self.tmp / f"{LABEL}.plist", self.tmp / "state", self.tmp / "log"
        self.original = plistlib.dumps(JOB)
        self.plist.write_bytes(self.original)
        self.plist.chmod(0o644)
        (self.tmp / "bin").mkdir()
        for name, body in {"plutil": PLUTIL, "launchctl": LAUNCHCTL, "id": "#!/bin/sh\necho ${FAKE_UID:-0}\n",
                           "sleep": "#!/bin/sh\n"}.items():
            tool = self.tmp / "bin" / name
            tool.write_text(body)
            tool.chmod(0o755)

    def run_script(self, *args: str, **env: str) -> subprocess.CompletedProcess[str]:
        full = dict(os.environ, PATH=f"{self.tmp / 'bin'}{os.pathsep}{os.environ['PATH']}", LOG=str(self.log),
                    MALUM_SERIAL_PLIST=str(self.plist), MALUM_SERIAL_STATE=str(self.state), **env)
        return subprocess.run(["bash", str(SCRIPT), *args], capture_output=True, text=True, env=full, check=False)

    def assert_untouched(self) -> None:
        self.assertEqual(self.plist.read_bytes(), self.original)
        self.assertFalse(Path(f"{self.plist}.new").exists())

    def test_apply_changes_only_the_timeout_and_undo_restores_the_file(self) -> None:
        result = self.run_script()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(plistlib.loads(self.plist.read_bytes()), {**JOB, "ExitTimeOut": 1})
        self.assertEqual(self.plist.stat().st_mode & 0o777, 0o644)
        self.assertEqual((self.state / "original.plist").read_bytes(), self.original)
        self.assertFalse(self.log.exists(), "launchd is only touched with --reload")
        again = self.run_script()
        self.assertIn("Already changed", again.stdout)
        self.assertEqual((self.state / "original.plist").read_bytes(), self.original)
        self.assertEqual(self.run_script("--undo").returncode, 0)
        self.assert_untouched()
        self.assertFalse(self.state.exists())
        self.assertNotEqual(self.run_script("--undo").returncode, 0)

    def test_reload_waits_until_the_old_job_is_gone(self) -> None:
        result = self.run_script("--reload")
        self.assertEqual(result.returncode, 0, result.stderr)
        load = f"bootstrap system {self.plist}"
        self.assertEqual(self.log.read_text().splitlines(), [f"bootout system/{LABEL}", load, load])

    def test_a_system_without_the_job_is_left_alone(self) -> None:
        self.plist.unlink()
        result = self.run_script("--reload")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertFalse(self.plist.exists() or self.state.exists() or self.log.exists())

    def test_another_job_a_broken_result_and_a_normal_user_change_nothing(self) -> None:
        self.assertNotEqual(self.run_script(BREAK="replace").returncode, 0)
        self.assert_untouched()
        self.assertNotEqual(self.run_script(FAKE_UID="501").returncode, 0)
        self.assert_untouched()
        self.original = plistlib.dumps({**JOB, "Label": "com.example.other"})
        self.plist.write_bytes(self.original)
        self.assertNotEqual(self.run_script().returncode, 0)
        self.assert_untouched()


if __name__ == "__main__":
    unittest.main()
