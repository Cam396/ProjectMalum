#!/usr/bin/env python3
"""Host-side tests for scripts/malum-display-keep.sh and .c (macOS tools are stubbed)."""
from __future__ import annotations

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
XCRUN = """#!/usr/bin/env bash
while [ $# -gt 1 ]; do [ "$1" = -o ] && echo built > "$2"; shift; done
"""


class TestJob(unittest.TestCase):
    def test_runs_the_installed_program_at_boot_and_when_the_file_changes(self) -> None:
        job = plistlib.loads(JOB.read_bytes())
        self.assertEqual(job["Label"], JOB.stem)
        self.assertEqual(job["ProgramArguments"], ["/Library/Application Support/Malum/malum-display-keep"])
        self.assertEqual(job["WatchPaths"], ["/Library/Preferences/com.apple.windowserver.displays.plist"])
        self.assertTrue(job["RunAtLoad"])
        self.assertNotIn("KeepAlive", job)

    def test_does_not_wait_behind_the_login(self) -> None:
        # Until it has run, a restart loses the value. launchd's default is reduced CPU and disk priority and 10 s between
        # two starts; on the Pi, busy after the login, the job then took a minute.
        job = plistlib.loads(JOB.read_bytes())
        self.assertEqual(job["ProcessType"], "Interactive")
        self.assertLessEqual(job["ThrottleInterval"], 1)
        self.assertFalse({"Nice", "LowPriorityIO", "LowPriorityBackgroundIO", "StartInterval",
                          "LimitLoadToSessionType"} & job.keys())


DRIVER = r"""
#define DISPLAY_KEEP_TEST
#include "malum-display-keep.c"
int main(int argc, char **argv) { /* first run?, then live and saved of each display: a digit each */
    for (int i = 2; i + 1 < argc; i += 2) {
        const double live = atof(argv[i]), saved = atof(argv[i + 1]);
        printf("%d", too_early(live, saved) ? 2 : to_save_again(live, saved, atoi(argv[1])));
    }
    return argc < 2;
}
"""


@unittest.skipUnless(shutil.which("cc"), "no C compiler")
class TestToSaveAgain(unittest.TestCase):
    @classmethod
    def setUpClass(cls) -> None:
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.program = Path(tmp.name) / "driver"
        subprocess.run(["cc", "-Wall", "-Wextra", "-Werror", "-I", str(SCRIPTS), "-x", "c", "-", "-o", str(cls.program)],
                       input=DRIVER, text=True, check=True)

    def again(self, displays: list[tuple[str, float]], saved: dict[str, float], first: bool = False) -> list[str]:
        args = [str(x) for uuid, live in displays for x in (live, saved.get(uuid, -1))]
        out = subprocess.run([str(self.program), str(int(first)), *args], check=True, capture_output=True, text=True).stdout
        self.assertEqual(len(out), len(displays))
        if "2" in out and first:
            return ["wait"]
        return [uuid for (uuid, _), digit in zip(displays, out) if digit == "1"]

    def test_the_value_macos_replaced_is_saved_again(self) -> None:
        for first in (False, True):
            self.assertEqual(self.again([("A", 0.9)], {"A": 1.0}, first), ["A"])
            self.assertEqual(self.again([("A", 0.9)], {}, first), ["A"])
            self.assertEqual(self.again([("A", 0.75)], {"A": 1}, first), ["A"])

    def test_a_saved_value_is_left_alone(self) -> None:
        # Otherwise each save would start the job again, for ever.
        self.assertEqual(self.again([("A", 0.8999999761581421)], {"A": 0.9}), [])
        self.assertEqual(self.again([("A", 0.9408)], {"A": 0.9408000111579895}), [])

    def test_the_first_run_sets_a_saved_value_too(self) -> None:
        # The file is right after a start, but WindowServer's configuration has "Off", which the login saves.
        self.assertEqual(self.again([("A", 0.9), ("B", 1.0)], {"A": 0.9, "B": 1.0}, True), ["A"])

    def test_the_first_run_waits_until_the_display_has_its_value(self) -> None:
        self.assertEqual(self.again([("A", 1.0)], {"A": 0.9}, True), ["wait"])
        self.assertEqual(self.again([("B", 0.8), ("A", 1.0)], {"A": 0.9, "B": 0.8}, True), ["wait"])

    def test_off_is_never_set(self) -> None:
        self.assertEqual(self.again([("A", 1.0)], {"A": 0.9}), [])
        for first in (False, True):
            self.assertEqual(self.again([("A", 1.0)], {}, first), [])
            self.assertEqual(self.again([("A", 1.0)], {"A": 1.0}, first), [])

    def test_only_the_display_that_lost_its_value(self) -> None:
        self.assertEqual(self.again([("A", 0.9), ("B", 0.8), ("C", 1.0)], {"A": 0.9, "B": 1.0, "C": 1.0, "D": 1.0}), ["B"])

    def test_values_that_make_no_sense(self) -> None:
        for first in (False, True):
            self.assertEqual(self.again([("A", 0.0), ("B", 0.5), ("C", 1.2)], {}, first), [])


class TestInstall(unittest.TestCase):
    def setUp(self) -> None:
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.tmp = Path(tmp.name)
        self.root, self.log = self.tmp / "root", self.tmp / "log"
        self.job = self.root / "Library/LaunchDaemons" / JOB.name
        self.dir = self.root / "Library/Application Support/Malum"
        self.program = self.dir / "malum-display-keep"
        self.here = self.tmp / "scripts"
        self.here.mkdir()
        for name in ("malum-display-keep.sh", "malum-display-keep.c", JOB.name):
            shutil.copy(SCRIPTS / name, self.here / name)
        (self.tmp / "bin").mkdir()
        for name, body in {"launchctl": LAUNCHCTL, "id": "#!/bin/sh\necho ${FAKE_UID:-0}\n", "sleep": "#!/bin/sh\n",
                           "stat": "#!/bin/sh\necho ${FAKE_CONSOLE:-501}\n", "codesign": "#!/bin/sh\n",
                           "xcode-select": "#!/bin/sh\nexit ${FAKE_NO_TOOLS:-0}\n", "xcrun": XCRUN}.items():
            tool = self.tmp / "bin" / name
            tool.write_text(body)
            tool.chmod(0o755)

    def run_script(self, *args: str, **env: str) -> subprocess.CompletedProcess[str]:
        full = dict(os.environ, PATH=f"{self.tmp / 'bin'}{os.pathsep}{os.environ['PATH']}", LOG=str(self.log),
                    MALUM_ROOT=str(self.root), **env)
        return subprocess.run(["bash", str(self.here / "malum-display-keep.sh"), *args], env=full, capture_output=True,
                              text=True)

    def test_install_twice_and_undo(self) -> None:
        for _ in range(2):
            self.assertEqual(self.run_script().returncode, 0)
            self.assertEqual(self.job.read_bytes(), JOB.read_bytes())
            self.assertEqual(self.program.read_text(), "built\n")
            self.assertEqual([p.stat().st_mode & 0o777 for p in (self.job, self.program, self.dir)], [0o644, 0o755, 0o755])
        self.assertIn(f"bootstrap system {self.job}", self.log.read_text())
        self.assertNotIn("gui/", self.log.read_text())
        self.assertEqual(self.run_script("--undo").returncode, 0)
        self.assertFalse(self.job.exists() or self.dir.exists())
        self.assertTrue(self.log.read_text().endswith(f"bootout system/{JOB.stem}\n"))

    def test_replaces_the_job_of_the_signed_in_user(self) -> None:
        old = self.root / "Library/LaunchAgents" / JOB.name
        for path in (old, self.dir / "display-keep.js"):
            path.parent.mkdir(parents=True, exist_ok=True)
            path.write_text("old")
        self.assertEqual(self.run_script().returncode, 0)
        self.assertFalse(old.exists() or (self.dir / "display-keep.js").exists())
        self.assertIn(f"bootout gui/501/{JOB.stem}\n", self.log.read_text())
        self.assertTrue(self.job.exists() and self.program.exists())

    def test_program_from_another_mac(self) -> None:
        self.assertNotEqual(self.run_script(FAKE_NO_TOOLS="2").returncode, 0)
        self.assertFalse(self.root.exists() or self.log.exists())  # an installed job goes on
        (self.here / "malum-display-keep").write_text("copied\n")
        self.assertEqual(self.run_script(FAKE_NO_TOOLS="2").returncode, 0)
        self.assertEqual(self.program.read_text(), "copied\n")

    def test_build_only(self) -> None:
        self.assertEqual(self.run_script("--build", str(self.tmp / "out"), FAKE_UID="501").returncode, 0)
        self.assertEqual((self.tmp / "out").read_text(), "built\n")
        self.assertFalse(self.root.exists() or self.log.exists())

    def test_needs_root_and_a_known_option(self) -> None:
        self.assertNotEqual(self.run_script(FAKE_UID="501").returncode, 0)
        self.assertNotEqual(self.run_script("--what").returncode, 0)
        self.assertFalse(self.root.exists())


if __name__ == "__main__":
    unittest.main()
