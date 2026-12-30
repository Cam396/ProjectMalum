# SPDX-License-Identifier: MIT
"""Host tests for Malum's custom xHCI light-sleep wake hook and USB storage pre-sleep flush."""

import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

import source_tree

TESTS = Path(__file__).resolve().parent
ROOT = source_tree.ROOT
PI = ROOT / source_tree.PI
KEXT = source_tree.KEXT


def cut(source: str, start: str, end: str = "\n}\n") -> str:
    at = re.search(re.escape(start) + r"[^;{]*\{", source).start()
    return source[at : source.index(end, at) + len(end)]


class TestUsbSleep(unittest.TestCase):
    def test_hook_registered_before_enable(self) -> None:
        entry = (PI / "kext/malum_pi5_entry.cpp").read_text()
        self.assertIn("if (!malum::apple_usb::selected()) malum::xhci::register_sleep();", entry)
        self.assertLess(
            entry.index("malum::xhci::register_sleep()"),
            entry.index("malum::sleep::enable()"),
        )
        # Must stay inside the malum::sleep::requested() guard.
        self.assertLess(
            entry.index("if (malum::sleep::requested())"),
            entry.index("malum::xhci::register_sleep()"),
        )

    def test_xhci_sleep_and_storage_flush(self) -> None:
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")

        xhci_src = (KEXT / "xhci_rp1.cpp").read_text()
        constants = re.findall(
            r"^inline constexpr [^;]*k(?:NumControllers|MaxSlotsPerHc|MaxPortResetTries|HubSilentLimit|"
            r"MaxHidDevs|RingTrbs|OpUsb|IrIman|IrImod|IrErdp|XhciMsi|Irq|Trb|Rp1Dma|OpPortSc|"
            r"XhciTrbBoundary)[^;]*;",
            xhci_src,
            re.M,
        )
        types = "".join("[[maybe_unused]] " + c + "\n" for c in constants)
        funcs = [
            "bool poll_event(",
            "void flush_erdp(",
            "bool has_pending_event(",
            "bool has_pending_hid_output(",
            "uint64_t read_cntpct_nonzero(",
            "void note_sleep_early_wake(",
            "bool wait_event_type(",
            "[[gnu::noinline]] bool pause_sleep_wake(",
            "[[gnu::noinline]] void resume_sleep_wake(",
            "struct SleepWakePause",
            "BulkTransportCtx *connected_transport(",
            "bool xhci_bulk_xfer(",
            "void xhci_interrupt(",
            "void stop_controller_interrupt(",
            "void stop_interrupts(",
            "bool start_controller_interrupt(",
            "bool start_interrupts(",
            "bool wait_for_xhci_interrupt(",
            "void xhci_worker_thread(",
            "bool usb_sleep_ready(",
            "void usb_will_sleep(",
            "void usb_did_wake(",
            "void register_sleep(",
        ]
        code = "".join(
            cut(xhci_src, f, "\n};\n" if f.startswith("struct ") else "\n}\n")
            for f in funcs
            if re.search(re.escape(f) + r"[^;{]*\{", xhci_src)
        )
        code = re.sub(r"__asm__ volatile\([^;]*\);", ";", code)
        code = code.replace(
            "bool wait_for_xhci_interrupt(uint64_t us) noexcept",
            "bool wait_for_xhci_interrupt(uint64_t us)",
        )

        stor_src = (KEXT / "usb_storage_rp1.cpp").read_text()
        stor_limits = "".join(
            re.findall(r"inline constexpr uint32_t k(?:BlockIoAttempts|ResetSettleUs) = .*\n", stor_src)
        )
        stor_code = stor_limits + "".join(
            cut(stor_src, f)
            for f in [
                "bot::Result command_locked(",
                "bool flush_locked(",
                "bool flush_all_caches(",
            ]
        )
        protocol = (KEXT / "usb_bulk_storage.hpp").read_text()
        protocol_inc = (
            re.sub(r"#pragma once|#include .*", "", protocol).split("// TEST UNIT READY state")[0]
            + "} // namespace malum::usb_stor::bot\n"
        )

        with tempfile.TemporaryDirectory() as tmp:
            t = Path(tmp)
            (t / "usb_sleep_types.inc").write_text(types)
            (t / "usb_sleep.inc").write_text(code)
            (t / "usb_stor_protocol.inc").write_text(protocol_inc)
            (t / "usb_stor_flush_all.inc").write_text(stor_code)
            exe = t / "usb_sleep_driver"
            subprocess.run(
                [
                    cxx,
                    "-std=c++20",
                    "-pthread",
                    "-O1",
                    "-g",
                    "-fsanitize=address,undefined",
                    "-fno-sanitize-recover=undefined",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-Wno-empty-body",
                    "-Wno-unused-function",
                    "-Wno-missing-field-initializers",
                    "-I",
                    tmp,
                    *KEXT.includes,
                    TESTS / "usb_sleep_driver.cpp",
                    "-o",
                    exe,
                ],
                check=True,
            )
            res = subprocess.run([exe], capture_output=True, text=True, timeout=60)
            self.assertEqual(res.returncode, 0, f"stdout:\n{res.stdout}\nstderr:\n{res.stderr}")
            self.assertIn("usb sleep: PASS", res.stdout)


if __name__ == "__main__":
    unittest.main()
