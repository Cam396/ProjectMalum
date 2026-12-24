#!/usr/bin/env python3
"""The screens of malum-install: what they show, when they're used, and that they change nothing but the output.

MALUM_UPDATE_SCREENS=1 rewrites installer_screens.txt, the expected screens. Look at the diff before committing it.
"""
from __future__ import annotations

import contextlib
import hashlib
import io
import json
import os
import pty
import re
import select
import signal
import struct
import sys
import tempfile
import textwrap
import time
import unittest
import uuid
from pathlib import Path
from types import SimpleNamespace
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parent))

import test_install_cli as cli  # noqa: E402
import install_compose as compose  # noqa: E402
import install_drive as drv  # noqa: E402
import install_events as events  # noqa: E402
import install_media as media  # noqa: E402
import installer_ui as ui  # noqa: E402
import malum_install as mi  # noqa: E402

HERE = Path(__file__).resolve().parent
EXPECTED = HERE / "installer_screens.txt"
DRIVE = drv.Drive("disk4", 500_107_862_016, "Samsung T7 Shield", "USB", ("EFI", "Holiday photos"), "f" * 16)
BLOCKS = "\u2580\u2584\u2588"
GB = 10 ** 9


class Run:
    """One Screen with a fake clock, a made-up drive and a cache in a temporary folder."""

    def __init__(self, folder: Path, size=(80, 24), speak=False, options=(), drive=DRIVE, reuse=None) -> None:
        self.time, self.out = 0.0, io.StringIO()
        target = ["--disk", drive.name] if drive else ["--out", str(folder / "malum.img")]
        self.args = mi.build_parser().parse_args(["--account", "cam", "--hostname", "malum", *target, *options])
        self.args.cache, self.args.build_kernel = folder / "cache", True
        self.screen = ui.Screen(self.args, out=self.out, env={"COLORTERM": "truecolor", "SSH_TTY": "x"}, speak=speak,
                                clock=lambda: self.time, size_of=lambda: size)
        self.screen.go_live = lambda log: None  # no thread: the test draws
        self.plan = mi.Plan()
        self.plan.drive, self.plan.fetch_plugin, self.plan.reuse = drive, True, reuse
        self.plan.image = folder / "cache/work/disk4.img" if drive else folder / "malum.img"
        self.plan.size = drive.size if drive else 29 << 30

    def show(self) -> None:
        self.screen.plan(self.args, self.plan, "build")

    def to(self, step: str) -> None:
        """Run up to the middle of this step."""
        s = self.screen
        if not s.steps:
            self.show()
        for key in [x.key for x in s.steps]:
            if key != "verify":
                s.start(key, f"Starting {key}")
            self.time += 60
            if key == "write":
                s.info("write", "Writing 18.1 GB to disk4")
            if key == step:
                total = {"ipsw": media.IPSW_BYTES, "metal": 19747562}.get(key, 18 * GB)
                label = {"ipsw": "Downloading the IPSW", "write": "Writing", "verify": "Verifying"}.get(key)
                if label:
                    s.progress(key, total // 3, total, label, 75e6)
                return
            if key not in ("write", "verify"):
                s.done(key, f"Finished {key}")
            elif key == "write":
                s.progress("write", 18 * GB, 18 * GB, "Writing")

    def take(self) -> str:
        text = self.out.getvalue()
        self.out.seek(0)
        self.out.truncate(0)
        return text


def words(text: str) -> str:
    """Without colours and logo; the log's name holds the time of day."""
    text = re.sub(r"\d{8}T\d{6}Z", "<time>", re.sub(r"\r?\x1b\[[0-9;]*[A-Za-z]", "", text))
    return "\n".join(line.rstrip() for line in text.splitlines()) + "\n"


class Folder(unittest.TestCase):
    def setUp(self) -> None:
        self.tmp = tempfile.TemporaryDirectory()
        self.addCleanup(self.tmp.cleanup)
        self.dir = Path(self.tmp.name).resolve()
        old = os.getcwd()
        os.chdir(self.dir)
        self.addCleanup(os.chdir, old)

    def run_of(self, *args, **kw) -> Run:
        run = Run(self.dir, *args, **kw)
        self.addCleanup(lambda: run.screen.log.out.close())
        return run


class TestLogo(unittest.TestCase):
    def test_is_the_logo_of_the_readme(self) -> None:
        svg = (HERE.parent / "docs/assets/logo/malum-icon.svg").read_text()
        grid = [["."] * 18 for _ in range(24)]
        names = {"#%02X%02X%02X" % rgb: letter for letter, rgb in ui.INK.items()}
        for x, y, w, h, fill in re.findall(r'<rect x="(\d+)" y="(\d+)" width="(\d+)" height="([\d.]+)" fill="(#\w+)"', svg):
            for row in range(round(float(h) / 10)):
                for col in range(int(w) // 10):
                    grid[int(y) // 10 - 1 + row][int(x) // 10 - 4 + col] = names[fill]
        self.assertEqual(ui.LOGO, ["".join(row) for row in grid])

    def test_fills_from_the_feet(self) -> None:
        for truecolor in (True, False):
            paint = ui.Paint(truecolor)
            empty, full = paint.logo(0), paint.logo(1)
            self.assertEqual({ui.width(line) for line in empty + full}, {18})
            before = 0
            for part in range(101):
                now = paint.logo(part / 100)
                coloured = sum(a == b for a, b in zip(now, full))
                self.assertGreaterEqual(coloured, before)
                self.assertEqual(now[12 - coloured:], full[12 - coloured:])
                before = coloured
            self.assertEqual(before, 12)
            self.assertNotIn(";2;" if not truecolor else ";5;", "".join(full))


class TestWhenUsed(unittest.TestCase):
    def test_only_for_a_person_at_a_terminal(self) -> None:
        tty = SimpleNamespace(isatty=lambda: True, encoding="UTF-8")
        env = {"TERM": "xterm-256color"}

        def used(argv=(), env=env, **streams) -> bool:
            with mock.patch.multiple(sys, **{"stdin": tty, "stdout": tty, "stderr": tty, **streams}):
                return ui.wanted(mi.build_parser().parse_args(list(argv)), env)

        self.assertTrue(used())
        self.assertTrue(used(["--disk", "disk4"]))
        for argv in (["--plain"], ["--json"], ["--non-interactive"], ["--dry-run"], ["doctor"], ["list-drives"],
                     ["clean"], ["--clean"], ["--list-drives"]):
            self.assertFalse(used(argv), argv)
        self.assertFalse(used(env={**env, "NO_COLOR": ""}))
        self.assertFalse(used(env={"TERM": "dumb"}))
        self.assertFalse(used(env={}))
        for name in ("stdin", "stdout", "stderr"):
            self.assertFalse(used(**{name: SimpleNamespace(isatty=lambda: False, encoding="UTF-8")}), name)
        self.assertFalse(used(stdout=SimpleNamespace(isatty=lambda: True, encoding="US-ASCII")))


class TestScreens(Folder):
    def all_screens(self) -> dict:
        found = {}

        def keep(name: str, run: Run) -> None:
            found[name] = words(run.take())

        run = self.run_of()
        run.screen.welcome()
        ok = [{"name": n, "status": "ok", "message": "", "data": {"free": 212e9}}
              for n in ("host", "tools", "space", "network")]
        with mock.patch.object(ui.sys, "platform", "darwin"):
            run.screen.check_computer(lambda quiet: quiet.result(0, "", checks=ok))
        keep("welcome", run)
        with mock.patch.object(drv, "drives", return_value=([DRIVE], [("disk0", "internal disk")])), \
                mock.patch.object(sys, "stdin", io.StringIO("1\n")):
            run.screen.choose_drive([])
        keep("drive", run)
        for name, size, speak in (("plan", (80, 24), False), ("plan narrow", (56, 24), False),
                                  ("plan VoiceOver", (80, 24), True)):
            run = self.run_of(size=size, speak=speak)
            run.show()
            run.screen.erase_box(DRIVE)
            keep(name, run)
        for step in ("ipsw", "build", "write", "verify"):
            run = self.run_of()
            run.to(step)
            run.take()
            run.screen.draw()
            keep(f"progress {step}", run)
        run = self.run_of(size=(60, 20))
        run.to("write")
        keep("progress narrow", run)
        run = self.run_of(speak=True)
        run.to("verify")
        run.screen.done("write", "Wrote it", verified=True)
        run.screen.result(0, "Done")
        keep("whole run VoiceOver", run)
        run = self.run_of()
        run.to("verify")
        run.screen.done("write", "Wrote it", verified=True)
        run.take()
        run.screen.result(0, "Done")
        keep("finished", run)
        run = self.run_of(drive=None)
        run.to("hash")
        run.screen.done("hash", "Hashed")
        run.take()
        run.screen.result(0, "Done")
        keep("finished image", run)
        return found

    def test_screens(self) -> None:
        found = self.all_screens()
        text = "".join(f"===== {name} =====\n{body}" for name, body in found.items()).rstrip("\n") + "\n"
        if os.environ.get("MALUM_UPDATE_SCREENS") == "1":
            EXPECTED.write_text(text, encoding="utf-8")
        self.maxDiff = None
        self.assertEqual(text, EXPECTED.read_text(encoding="utf-8"))
        for name, body in found.items():
            lines = body.splitlines()
            limit = 56 if name == "plan narrow" else 60 if name == "progress narrow" else 80
            self.assertLess(max(map(len, lines)), limit, name)
            if "whole" not in name and "narrow" not in name:
                self.assertLessEqual(len(lines), 24, name)
            if "VoiceOver" in name or "narrow" in name:
                self.assertFalse(set(BLOCKS) & set(body), name)
            allowed = set(BLOCKS + "\u2713\u203a\u00b7\u250f\u2501\u2513\u2503\u2517\u251b")
            self.assertFalse({c for c in body if ord(c) > 126} - allowed, name)

    def test_no_redraw_without_the_picture(self) -> None:
        run = self.run_of(speak=True)
        run.to("verify")
        self.assertNotRegex(run.take(), r"\x1b\[\d*[AJKH]|\r")

    def test_an_error_in_every_phase(self) -> None:
        for step in ("ipsw", "metal", "kernel", "images", "boot", "build", "write", "verify"):
            with self.subTest(step):
                run = self.run_of()
                run.to(step)
                run.take()
                log = self.dir / "cache/logs/x-build.log"
                run.screen.result(events.BUILD, f"it broke (exit 1). Last lines of {log}:\nsecret detail\nmore", "fix it")
                text = words(run.take())
                self.assertIn(ui.TROUBLE[step][0], text)
                self.assertIn("What happened  It broke (exit 1).", text)
                self.assertNotIn("secret detail", text)
                self.assertIn("cache/logs/x-build.log", text)
                self.assertIn("Run the same command again.", text)
                self.assertIn("is erased and not finished" if step in ("write", "verify") else "wasn't touched",
                              " ".join(text.split()))
                self.assertLessEqual(max(map(len, text.splitlines())), 79)

    def test_errors_before_the_work(self) -> None:
        for error, title, detail in (
                (mi.usage("bad size", "--size 64g"), "One thing is missing", "--size 64g"),
                (events.InstallError("5 GB free in /x", events.PREFLIGHT), "isn't ready yet", "5 GB free in /x."),
                (events.InstallError("disk0 can't be used: internal disk", events.REFUSED), "to be safe", "internal"),
                (events.InstallError("cancelled. Nothing was changed", events.REFUSED), "Cancelled", "nothing was")):
            run = self.run_of()
            run.screen.result(error.code, str(error), error.hint)
            text = words(run.take())
            self.assertIn(title, text)
            self.assertIn(detail, text)
            self.assertIn("No drive was touched", text)

    def test_system_errors_in_words(self) -> None:
        self.assertIn("unplugged", ui.in_words("install_drive: [Errno 6] Device not configured: '/dev/rdisk4'"))
        self.assertIn("no space left", ui.in_words("[Errno 28] No space left on device").lower())
        self.assertEqual(ui.in_words("install_drive: read-back mismatch"), "read-back mismatch")

    def test_ctrl_c_says_what_state_the_drive_is_in(self) -> None:
        for step, state in ((None, "No drive was touched"), ("ipsw", "wasn't touched"), ("build", "wasn't touched"),
                            ("write", "erased and not finished"), ("verify", "wasn't checked to the end")):
            run = self.run_of()
            if step:
                run.to(step)
            run.take()
            run.screen.result(events.INTERRUPTED, "interrupted")
            text = " ".join(words(run.take()).split())
            self.assertIn("Stopped", text)
            self.assertIn(state, text, step)

    def test_progress_follows_the_time_and_only_grows(self) -> None:
        """A run whose steps take other times than expected, with a drive that gets slower in the middle."""
        run = self.run_of()
        run.show()
        s, seen = run.screen, []

        def step(key: str, seconds: int, label: str = "", total: int = 0, slow: bool = False) -> None:
            if key != "verify":
                s.start(key, "")
            for second in range(1, seconds + 1):
                run.time += 1
                if label:
                    part = second / seconds
                    s.progress(key, int(total * (part ** 0.5 if slow else part)), total, label)
                seen.append((run.time, s.overall()))
            if key not in ("ipsw", "write"):
                s.done("write" if key == "verify" else key, "")

        step("ipsw", 600, "Downloading the IPSW", media.IPSW_BYTES)
        step("ipsw", 30, "Checking IPSW", media.IPSW_BYTES)
        s.done("ipsw", "")
        for key, seconds in (("metal", 2), ("kernel", 12), ("images", 90), ("boot", 2), ("build", 80)):
            step(key, seconds)
        step("write", 400, "Writing", 18 * GB, slow=True)
        step("verify", 200, "Verifying", 18 * GB)
        parts = [part for _, part in seen]
        self.assertEqual(parts, sorted(parts))
        self.assertLess(parts[-1], 1)
        self.assertEqual(s.overall(), 1.0)
        end = seen[-1][0]
        for now, part in seen:
            self.assertAlmostEqual(part, now / end, delta=0.2, msg=f"after {now} s of {end}")

    def test_a_stalled_download_does_not_move_it(self) -> None:
        run = self.run_of()
        run.to("ipsw")
        before = run.screen.overall()
        for _ in range(100):
            run.time += 60
            run.screen.progress("ipsw", media.IPSW_BYTES // 3, media.IPSW_BYTES, "Downloading the IPSW")
        self.assertLess(run.screen.overall(), before + 0.05)

    def test_password_is_nowhere(self) -> None:
        run = self.run_of()
        run.args.password = "correct horse"
        run.screen.guided = True
        run.to("write")
        run.screen.result(events.WRITE, "writing disk4 failed")
        run.screen.log.out.flush()
        self.assertNotIn("horse", run.take() + run.screen.log_path.read_text() + run.screen.command())


# ---- in a real terminal ------------------------------------------------------------------------

class Terminal:
    """Enough of a terminal to know what is on the screen after redraws."""

    def __init__(self) -> None:
        self.lines, self.row, self.col = [""], 0, 0

    def feed(self, text: str) -> None:
        for piece in re.findall(r"\x1b\[[0-9;?]*[A-Za-z]|\r|\n|[^\x1b\r\n]+|\x1b", text):
            if piece == "\r":
                self.col = 0
            elif piece == "\n":
                self.row += 1
                if self.row == len(self.lines):
                    self.lines.append("")
            elif piece.startswith("\x1b["):
                count = int(piece[2:-1]) if piece[2:-1].isdigit() else 0
                if piece.endswith("A"):
                    self.row -= count or 1
                elif piece.endswith("K"):
                    self.lines[self.row] = self.lines[self.row][:self.col]
                elif piece.endswith("J"):
                    self.lines[self.row] = self.lines[self.row][:self.col]
                    del self.lines[self.row + 1:]
            else:
                line = self.lines[self.row].ljust(self.col)
                self.lines[self.row] = line[:self.col] + piece + line[self.col + len(piece):]
                self.col += len(piece)


def in_terminal(run, answers: list = (), env: dict | None = None, interrupt: str | None = None, size=(24, 80)) -> tuple:
    """run() in a child with its own terminal: (exit code, everything it wrote). answers are (text to wait for, reply)."""
    import fcntl
    import termios
    pid, fd = pty.fork()
    if pid == 0:
        code = 99
        try:
            os.environ.pop("NO_COLOR", None)
            os.environ.update({"TERM": "xterm-256color", "COLORTERM": "truecolor", **(env or {})})
            sys.stdin, sys.stdout, sys.stderr = (open(n, m, encoding="utf-8", closefd=False)
                                                 for n, m in ((0, "r"), (1, "w"), (2, "w")))
            signal.signal(signal.SIGINT, signal.default_int_handler)
            time.sleep(0.2)
            code = run()
            sys.stdout.flush()
        finally:
            os._exit(code)
    fcntl.ioctl(fd, termios.TIOCSWINSZ, struct.pack("HHHH", *size, 0, 0))
    text, answers, seen, end = "", list(answers), 0, time.monotonic() + 60
    while time.monotonic() < end:
        if not select.select([fd], [], [], 0.2)[0]:
            continue
        try:
            data = os.read(fd, 65536)
        except OSError:
            break
        if not data:
            break
        text += data.decode("utf-8", "replace")
        plain = ui.SGR.sub("", text)
        if answers and answers[0][0] in plain[seen:]:
            seen = plain.index(answers[0][0], seen) + len(answers[0][0])
            os.write(fd, answers.pop(0)[1].encode())
        if interrupt and interrupt in plain:
            os.write(fd, b"\x03")
            interrupt = None
    else:
        os.kill(pid, signal.SIGKILL)
    code = os.waitstatus_to_exitcode(os.waitpid(pid, 0)[1]) if hasattr(os, "waitstatus_to_exitcode") else \
        os.WEXITSTATUS(os.waitpid(pid, 0)[1])
    os.close(fd)
    return code, text.replace("\r\n", "\n"), answers


WRITER = """
import json, sys, time
a = sys.argv
def tell(step, status, message, **more):
    print(json.dumps(dict(v=1, t=0, step=step, status=status, pct=None, message=message, **more)), flush=True)
image, result = a[a.index("--image") + 1], a[a.index("--result") + 1]
json.dump(a[1:], open(image + ".argv", "w"))
print("noise from a helper", file=sys.stderr, flush=True)
tell("write", "info", "Writing 0.1 GB to sdb")
for i in range(6):
    tell("write", "progress", "Writing", done=i * 20000000, total=100000000)
    time.sleep(0.4)
tell("verify", "progress", "Verifying", done=100000000, total=100000000)
json.dump(dict(disk="sdb", model="Test Stick", size=1, bytes_written=1, verified=True), open(result, "w"))
tell("eject", "info", "sdb is written and synced.")
"""


class TestTerminal(cli.Contract):
    def setUp(self) -> None:
        super().setUp()
        (self.dir / "writer.py").write_text(WRITER)
        for p in (mock.patch.object(mi, "sudo_prefix", lambda args: [sys.executable, str(self.dir / "writer.py")]),
                  mock.patch.object(ui.Screen, "before_sudo", lambda self, why: None),
                  mock.patch.object(ui, "voiceover", lambda: False)):
            p.start()
            self.addCleanup(p.stop)
        self.log = lambda: next((self.cache / "logs").glob("*-install.log")).read_text()

    def argv(self, *extra: str) -> list:
        return ["--base-image", str(self.base), "--boot-from-base", "--cache", str(self.cache), *extra]

    def test_a_whole_run_to_a_drive(self) -> None:
        code, text, left = in_terminal(lambda: mi.main(self.argv("--disk", "sdb")),
                                       [("Type ERASE sdb", "ERASE sdb\n"), ("Continue? [y/N]", "y\n")])
        self.assertEqual((code, left), (0, []), text)
        self.assertIn("THIS DRIVE WILL BE ERASED", text)
        self.assertIn("Writing the drive: 80 MB of 100 MB", ui.SGR.sub("", text))
        self.assertNotIn("noise from a helper", text)
        self.assertIn("noise from a helper", self.log())
        self.assertIn("Composing sdb.img", self.log())
        self.assertTrue(text.count("\x1b[?25l") == text.count("\x1b[?25h") == 1)  # the cursor is back
        t = Terminal()
        t.feed(ui.SGR.sub("", text))
        final = "\n".join(t.lines)
        self.assertIn("Your Pi is ready", final)
        self.assertNotIn("Installing Malum", final)  # the progress is gone, nothing of it is left behind

    def test_the_typed_confirmation_is_as_strict_as_before(self) -> None:
        with mock.patch.object(mi, "compose_flow", side_effect=AssertionError("went too far")):
            for reply in ("\n", "y\n", "yes\n", "ERASE\n", "erase sdb\n", "ERASE sdc\n", "sdb\n", "\x04"):
                code, text, _ = in_terminal(lambda: mi.main(self.argv("--disk", "sdb")), [("Type ERASE sdb", reply)])
                self.assertEqual(code, events.INTERRUPTED if reply == "\x04" else events.REFUSED, reply)
                self.assertRegex(text, "nothing was changed|wasn't touched")
            code, text, _ = in_terminal(lambda: mi.main(self.argv("--disk", "sdb")),
                                        [("Type ERASE sdb", "ERASE sdb\n"), ("Continue? [y/N]", "\n")])
            self.assertEqual(code, events.REFUSED)

    def test_ctrl_c_while_writing(self) -> None:
        code, text, _ = in_terminal(lambda: mi.main(self.argv("--disk", "sdb")),
                                    [("Type ERASE sdb", "ERASE sdb\n"), ("Continue? [y/N]", "y\n")],
                                    interrupt="Writing the drive: 40 MB")
        self.assertEqual(code, events.INTERRUPTED, text)
        self.assertIn("is erased and not finished", " ".join(ui.SGR.sub("", text).split()))
        self.assertTrue(text.rstrip().endswith("kept."), text[-300:])  # and nothing is left running
        self.assertIn("\x1b[?25h", text)

    def test_a_bug_goes_to_the_log(self) -> None:
        with mock.patch.object(mi.compose, "compose", side_effect=ZeroDivisionError("boom")):
            code, text, _ = in_terminal(lambda: mi.main(self.argv("--disk", "sdb", "--yes")),
                                        [("Type ERASE sdb", "ERASE sdb\n")])
        self.assertEqual(code, events.ERROR)
        self.assertIn("The installer has a bug", text)
        self.assertNotIn("Traceback", text)
        self.assertIn("ZeroDivisionError", self.log())

    def test_guided(self) -> None:
        with mock.patch.object(mi, "DEFAULT_CACHE", self.cache), \
                mock.patch.object(media, "reachable", lambda url: None):
            code, text, left = in_terminal(lambda: mi.main([]), [
                ("Path of the image", str(self.base) + "\n"), ("Press Return", "\n"), ("Drive number", "9\n"),
                ("Drive number", "1\n"),
                ("Type ERASE sdb", "ERASE sdb\n"), ("Continue? [y/N]", "y\n")])
        self.assertEqual((code, left), (0, []), text)
        for part in ("Welcome to Malum", "This computer is supported", "The plan", "Your Pi is ready"):
            self.assertIn(part, text)
        self.assertIn("--boot-from-base", self.log().split("without questions:")[1].splitlines()[0])

    def test_the_logo_builds_up_once(self) -> None:
        def welcome() -> int:
            args = mi.build_parser().parse_args([])
            began = time.monotonic()
            ui.Screen(args).welcome()
            print(f"took {time.monotonic() - began:.2f}")
            return 0 if sys.stdin.readline() == "after\n" else 1

        frames = {}
        for name, answers, env in (("whole", [("took", "after\n")], {}),
                                   ("skipped", [("Ctrl-C stops", " "), ("took", "after\n")], {}),
                                   ("ssh", [("took", "after\n")], {"SSH_CONNECTION": "1.2.3.4 5 6.7.8.9 22"})):
            for old in ("SSH_CONNECTION", "SSH_TTY"):
                os.environ.pop(old, None)
            code, text, left = in_terminal(welcome, answers, env)
            self.assertEqual((code, left), (0, []), text)
            t = Terminal()
            t.feed(ui.SGR.sub("", text))
            screen = "\n".join(t.lines)
            for line in ui.Paint(True).logo():
                self.assertIn(ui.SGR.sub("", line).rstrip(), screen)
            self.assertIn("Welcome to Malum", screen)
            frames[name] = text.count("\x1b[12A")
            seconds = float(re.search(r"took ([\d.]+)", text).group(1))
            self.assertLess(seconds, 1.5 if name == "whole" else 0.5)
        self.assertEqual((frames["whole"], frames["ssh"]), (25, 0))
        self.assertLess(frames["skipped"], 20)

    def test_plain_text_when_asked(self) -> None:
        shown = []
        for extra, env in ((["--plain"], {}), ([], {"NO_COLOR": "1"}), ([], {"TERM": "dumb"})):
            out = self.dir / "same.img"
            code, text, _ = in_terminal(lambda: mi.main(self.argv("--out", str(out), "--yes", *extra)), env=env)
            self.assertEqual(code, 0, text)
            self.assertNotIn("\x1b", text)
            self.assertIn("Malum installer on ", text)
            self.assertIn("Disks this run touches: none; output is a file", text)
            shown.append(text)
            mi.remove_image(out)
        self.assertFalse(list((self.cache / "logs").glob("*-install.log")) if (self.cache / "logs").is_dir() else [])


class TestSameImage(cli.Contract):
    """The screens decide nothing: the same image, manifest and helper commands with and without them."""

    def frozen(self, argv: list, answers: list = ()) -> tuple:
        ids = [uuid.UUID(int=i + 1) for i in range(50)]

        def run() -> int:
            with mock.patch.object(uuid, "uuid4", side_effect=ids), \
                    mock.patch.object(mi.time, "gmtime", lambda *a: time.struct_time((2026, 12, 24, 0, 0, 0, 3, 358, 0))), \
                    mock.patch.object(compose.fat32.time, "time", lambda: 1.8e9), \
                    mock.patch.object(ui.Screen, "before_sudo", lambda self, why: None), \
                    mock.patch.object(ui, "voiceover", lambda: False):
                return mi.main(argv)
        return in_terminal(run, answers)

    def test_same_bytes_from_a_base_image(self) -> None:
        got = {}
        for name, extra in (("plain", ["--plain"]), ("screens", [])):
            out = self.dir / "image.img"
            cache = self.dir / "cache"
            code, text, _ = self.frozen(["--base-image", str(self.base), "--boot-from-base", "--cache", str(cache),
                                         "--out", str(out), "--size", "96m", "--yes", *extra])
            self.assertEqual(code, 0, text)
            self.assertEqual("Your image is ready" in text, name == "screens")
            got[name] = (hashlib.sha256(out.read_bytes()).hexdigest(),
                         json.loads(compose.manifest_path(out).read_text()))
            mi.remove_image(out)
        self.assertEqual(got["plain"], got["screens"])

    def test_same_commands_in_a_mac_build(self) -> None:
        """Everything of a Mac build up to the helpers, which get the same command lines and files."""
        key = self.dir / "key.pub"
        key.write_text("ssh-ed25519 AAAA me\n")
        password = self.dir / "pw"
        password.write_text("correct horse\n")
        record = self.dir / "record.json"

        def logged(cmd, log, rep, step, verbose, tag="") -> int:
            work = self.cache / "work"
            image = Path(cmd[cmd.index("--out") + 1])
            boot = {p.name: hashlib.sha256(p.read_bytes()).hexdigest() for p in sorted((work / "boot").iterdir())}
            private = {p.name: len(p.read_bytes()) for p in sorted(Path(cmd[cmd.index("--account") + 1]).parent.iterdir())}
            record.write_text(json.dumps([re.sub(r"private\.\w+", "private", " ".join(cmd)), boot, private,
                                          (work / "receipt.json").read_text()]))
            image.write_bytes(b"image")
            receipt = json.loads((work / "receipt.json").read_text())
            receipt["layout"] = {"root_partuuid": "X"}
            (work / "receipt.json").write_text(json.dumps(receipt))
            return 0

        def stage(boot, args) -> list:
            boot.mkdir(parents=True, exist_ok=True)
            (boot / "kernel_2712.img").write_bytes(b"kernel")
            return ["kernel_2712.img"]

        def kernel(args, rep, p, ipsw, out) -> None:
            p.kernel = {"sha256": "k" * 64, "boot_args": args.boot_args}

        got = {}
        patches = [mock.patch.object(mi, "check_host", lambda: "27.4"), mock.patch.object(mi, "run_logged", logged),
                   mock.patch.object(drv, "host", return_value="darwin"),
                   mock.patch.object(drv, "drives", return_value=([DRIVE], [])),
                   mock.patch.object(mi.shutil, "disk_usage", lambda p: SimpleNamespace(free=10 ** 12)),
                   mock.patch.object(media, "download_ipsw", lambda cache: cache / "x.ipsw"),
                   mock.patch.object(media, "fetch_plugin", lambda d: d / "MalumV3DMetal.bundle"),
                   mock.patch.object(mi, "bundle_cdhashes", lambda b: list(mi.metal_plugin.CDHASHES)),
                   mock.patch.object(mi, "make_kernel", kernel), mock.patch.object(mi, "stage_boot", stage),
                   mock.patch.object(media, "extract_images", lambda ipsw, d: {"os": "sha"}),
                   mock.patch.object(mi, "stage_radio", lambda k, args: "pinned")]
        for p in patches:
            p.start()
            self.addCleanup(p.stop)
        for name, extra in (("plain", ["--plain"]), ("screens", [])):
            out = self.dir / "mac.img"
            code, text, _ = self.frozen(["--cache", str(self.cache), "--out", str(out), "--size", "29g", "--account",
                                         "cam", "--password-file", str(password), "--auto-login", "--ssh-key",
                                         str(key), "--hostname", "malum", "--yes", *extra])
            self.assertEqual(code, 0, text)
            self.assertNotIn("horse", text)
            got[name] = (json.loads(record.read_text()), json.loads(compose.manifest_path(out).read_text()))
            mi.remove_image(out)
        self.assertEqual(got["plain"], got["screens"])


class TestSudo(Folder):
    def test_asks_only_when_needed(self) -> None:
        log = self.dir / "calls"
        sudo = self.dir / "sudo"
        for works, want in ((0, ["-n true"]), (1, ["-n true", "-v -p   Password for this computer: "])):
            log.write_text("")
            sudo.write_text(textwrap.dedent(f"""\
                #!/bin/sh
                echo "$*" >> {log}
                [ "$1" = -n ] && exit {works}
                exit 0
                """))
            sudo.chmod(0o755)
            run = self.run_of()
            with mock.patch.dict(os.environ, {"PATH": f"{self.dir}:{os.environ['PATH']}"}):
                run.screen.before_sudo("The next step needs it.")
            self.assertEqual(log.read_text().splitlines(), want)
            self.assertEqual("The next step needs it." in run.take(), bool(works))


if __name__ == "__main__":
    with contextlib.suppress(KeyboardInterrupt):
        unittest.main()
