#!/usr/bin/env python3
"""Host-side tests for scripts/malum-display-keep.sh and .js (macOS tools are stubbed)."""
from __future__ import annotations

import json
import os
import plistlib
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

SCRIPTS = Path(__file__).resolve().parent.parent / "scripts"
JOB = SCRIPTS / "local.malum.display-keep.plist"
LAUNCHCTL = """#!/usr/bin/env bash
echo "$*" >> "$LOG"
if [ "$1" = bootstrap ] && [ ! -e "$LOG.tried" ]; then touch "$LOG.tried"; exit 5; fi  # still stopping
"""


class TestJob(unittest.TestCase):
    def test_runs_the_installed_script_when_the_file_changes(self) -> None:
        job = plistlib.loads(JOB.read_bytes())
        self.assertEqual(job["Label"], JOB.stem)
        self.assertEqual(job["ProgramArguments"], ["/usr/bin/osascript", "-l", "JavaScript",
                                                   "/Library/Application Support/Malum/display-keep.js"])
        self.assertEqual(job["WatchPaths"], ["/Library/Preferences/com.apple.windowserver.displays.plist"])
        self.assertEqual(job["LimitLoadToSessionType"], "Aqua")
        self.assertTrue(job["RunAtLoad"])
        self.assertNotIn("KeepAlive", job)


@unittest.skipUnless(shutil.which("node"), "node is not installed")
class TestToSaveAgain(unittest.TestCase):
    def again(self, displays: list[tuple[str, float]], saved: dict[str, object]) -> list[str]:
        code = ((SCRIPTS / "malum-display-keep.js").read_text(encoding="utf-8")
                + "\nconst [d, s] = JSON.parse(process.argv[1]);"
                + "\nconsole.log(JSON.stringify(toSaveAgain(d, s).map(x => x.uuid)));")
        arg = json.dumps([[{"id": i, "uuid": u, "live": f} for i, (u, f) in enumerate(displays)], saved])
        return json.loads(subprocess.run(["node", "-e", code, arg], check=True, capture_output=True, text=True).stdout)

    def test_the_value_macos_replaced_is_saved_again(self) -> None:
        self.assertEqual(self.again([("A", 0.9)], {"A": 1.0}), ["A"])
        self.assertEqual(self.again([("A", 0.9)], {}), ["A"])
        self.assertEqual(self.again([("A", 0.75)], {"A": 1}), ["A"])

    def test_a_saved_value_is_left_alone(self) -> None:
        # Otherwise each save would start the job again, for ever.
        self.assertEqual(self.again([("A", 0.8999999761581421)], {"A": 0.9}), [])
        self.assertEqual(self.again([("A", 0.9408)], {"A": 0.9408000111579895}), [])

    def test_off_is_never_set(self) -> None:
        self.assertEqual(self.again([("A", 1.0)], {"A": 0.9}), [])
        self.assertEqual(self.again([("A", 1.0)], {}), [])

    def test_only_the_display_that_lost_its_value(self) -> None:
        self.assertEqual(self.again([("A", 0.9), ("B", 0.8), ("C", 1.0)], {"A": 0.9, "B": 1.0, "C": 1.0, "D": 1.0}), ["B"])

    def test_values_that_make_no_sense(self) -> None:
        self.assertEqual(self.again([("A", 0.0), ("B", 0.5), ("C", 1.2)], {}), [])


class TestInstall(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.tmp = Path(tmp.name)
        self.root, self.log = self.tmp / "root", self.tmp / "log"
        self.job = self.root / "Library/LaunchAgents" / JOB.name
        self.js = self.root / "Library/Application Support/Malum/display-keep.js"
        (self.tmp / "bin").mkdir()
        for name, body in {"launchctl": LAUNCHCTL, "id": "#!/bin/sh\necho ${FAKE_UID:-0}\n", "sleep": "#!/bin/sh\n",
                           "stat": "#!/bin/sh\necho ${FAKE_CONSOLE:-501}\n"}.items():
            tool = self.tmp / "bin" / name
            tool.write_text(body)
            tool.chmod(0o755)

    def run_script(self, *args: str, **env: str) -> subprocess.CompletedProcess[str]:
        full = dict(os.environ, PATH=f"{self.tmp / 'bin'}{os.pathsep}{os.environ['PATH']}", LOG=str(self.log),
                    MALUM_ROOT=str(self.root), **env)
        return subprocess.run(["bash", str(SCRIPTS / "malum-display-keep.sh"), *args], env=full, capture_output=True,
                              text=True)

    def test_install_twice_and_undo(self) -> None:
        for _ in range(2):
            self.assertEqual(self.run_script().returncode, 0)
            self.assertEqual(self.job.read_bytes(), JOB.read_bytes())
            self.assertEqual(self.js.read_bytes(), (SCRIPTS / "malum-display-keep.js").read_bytes())
            self.assertEqual([p.stat().st_mode & 0o777 for p in (self.job, self.js, self.js.parent)], [0o644, 0o644, 0o755])
        self.assertIn(f"bootstrap gui/501 {self.job}", self.log.read_text())
        self.assertEqual(self.run_script("--undo").returncode, 0)
        self.assertFalse(self.job.exists() or self.js.parent.exists())
        self.assertTrue(self.log.read_text().endswith(f"bootout gui/501/{JOB.stem}\n"))

    def test_nobody_signed_in(self) -> None:
        done = self.run_script(FAKE_CONSOLE="0")
        self.assertEqual(done.returncode, 0)
        self.assertIn("next login", done.stdout)
        self.assertTrue(self.job.exists())
        self.assertFalse(self.log.exists())

    def test_needs_root_and_a_known_option(self) -> None:
        self.assertNotEqual(self.run_script(FAKE_UID="501").returncode, 0)
        self.assertNotEqual(self.run_script("--what").returncode, 0)
        self.assertFalse(self.root.exists())


if __name__ == "__main__":
    unittest.main()
