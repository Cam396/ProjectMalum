#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Host tests for sleep-aware monotonic clock hooks, KPI resolution, and binary patching."""
from __future__ import annotations

import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TESTS = Path(__file__).resolve().parent
sys.path.insert(0, str(TESTS))
import source_tree  # noqa: E402

import build_malum_kext  # noqa: E402
import gen_vma2_kpi  # noqa: E402

ROOT = source_tree.ROOT
PI = ROOT / source_tree.PI

FAKE_VMA2_KPI_HPP = """\
#pragma once
#include <stdint.h>
extern "C" {
uint64_t kpi_mach_absolute_time(void);
int kpi_sysctl_handle_opaque(void *oidp, void *arg1, int arg2, void *req);
int kpi_pl031_monotonicclock_usecs_body(void *oidp, void *arg1, int arg2, void *req);
int kpi_pl031_monotonicclock_body(void *oidp, void *arg1, int arg2, void *req);
}
"""


def _seg_cmd(name: bytes, va: int, fo: int, sz: int) -> bytes:
    return struct.pack(
        "<2I16s4Q4I",
        0x19,
        72,
        name.ljust(16, b"\x00"),
        va,
        sz,
        fo,
        sz,
        0,
        0,
        0,
        0,
    )


def _fileset_cmd(entry_id: bytes, vmaddr: int, fileoff: int) -> bytes:
    raw_name = entry_id + b"\x00"
    padded = raw_name + b"\x00" * ((8 - len(raw_name) % 8) % 8)
    size = 32 + len(padded)
    return struct.pack("<IIQQII", gen_vma2_kpi.LC_FILESET_ENTRY, size, vmaddr, fileoff, 32, 0) + padded


def _macho_header(ncmds: int, sizeofcmds: int) -> bytes:
    return struct.pack("<8I", 0xFEEDFACF, 0x0100000C, 0, 12, ncmds, sizeofcmds, 0, 0)


class TestClockSleepHost(unittest.TestCase):
    def test_hooks_and_xnu_wake_model(self) -> None:
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        with tempfile.TemporaryDirectory() as td:
            tmp = Path(td)
            (tmp / "vma2_kpi.hpp").write_text(FAKE_VMA2_KPI_HPP)
            exe = tmp / "clock_sleep_driver"
            subprocess.run(
                [
                    cxx,
                    "-std=c++20",
                    "-O1",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-fsanitize=undefined",
                    "-DMALUM_HOST_TEST",
                    f"-I{tmp}",
                    f"-I{ROOT / 'core/kext'}",
                    f"-I{PI / 'kext'}",
                    str(PI / "kext/clock_sleep_pi5.cpp"),
                    str(TESTS / "clock_sleep_driver.cpp"),
                    "-o",
                    str(exe),
                ],
                check=True,
            )
            out = subprocess.run([str(exe)], check=True, capture_output=True, text=True, timeout=60).stdout
            self.assertIn("clock_sleep: PASS", out)


class TestPl031ResolverAndPatch(unittest.TestCase):
    def test_resolves_dedicated_pl031_fileset_entry(self) -> None:
        base = gen_vma2_kpi.VIRT_BASE
        text_va, text_fo, text_sz = base + 0x1000, 0x1000, 0x1000
        vp_data_va, vp_data_fo, vp_data_sz = base + 0x2000, 0x2000, 0x1000
        pl_data_va, pl_data_fo, pl_data_sz = base + 0x3000, 0x3000, 0x1000
        vp_hdr_fo, pl_hdr_fo = 0x4000, 0x4400

        vp_usecs_va, vp_secs_va = text_va + 0x100, text_va + 0x140
        pl_usecs_va, pl_secs_va = text_va + 0x200, text_va + 0x240
        str_usecs_va, str_secs_va = vp_data_va + 0x10, vp_data_va + 0x40

        top_lcs = (
            _seg_cmd(b"__TEXT_EXEC", text_va, text_fo, text_sz)
            + _seg_cmd(b"__DATA", vp_data_va, vp_data_fo, vp_data_sz + pl_data_sz)
            + _fileset_cmd(b"com.apple.driver.AppleVirtualPlatform", base + vp_hdr_fo, vp_hdr_fo)
            + _fileset_cmd(b"com.apple.driver.ApplePL031RTC", base + pl_hdr_fo, pl_hdr_fo)
        )
        img = bytearray(0x5000)
        img[: 32 + len(top_lcs)] = _macho_header(4, len(top_lcs)) + top_lcs

        vp_lcs = _seg_cmd(b"__DATA", vp_data_va, vp_data_fo, vp_data_sz)
        img[vp_hdr_fo : vp_hdr_fo + 32 + len(vp_lcs)] = _macho_header(1, len(vp_lcs)) + vp_lcs
        pl_lcs = _seg_cmd(b"__DATA", pl_data_va, pl_data_fo, pl_data_sz)
        img[pl_hdr_fo : pl_hdr_fo + 32 + len(pl_lcs)] = _macho_header(1, len(pl_lcs)) + pl_lcs

        for va in (vp_usecs_va, vp_secs_va, pl_usecs_va, pl_secs_va):
            struct.pack_into("<II", img, text_fo + (va - text_va), gen_vma2_kpi.INSN_BTI_C, gen_vma2_kpi.INSN_PACIBSP)

        img[vp_data_fo + 0x10 : vp_data_fo + 0x10 + 21] = b"monotonicclock_usecs\x00"
        img[vp_data_fo + 0x40 : vp_data_fo + 0x40 + 15] = b"monotonicclock\x00"

        # AppleVirtualPlatform's oids (must NOT be chosen)
        struct.pack_into("<QQ", img, vp_data_fo + 0x100, str_usecs_va, vp_usecs_va)
        struct.pack_into("<QQ", img, vp_data_fo + 0x150, str_secs_va, vp_secs_va)
        # ApplePL031RTC's oids (must be chosen)
        struct.pack_into("<QQ", img, pl_data_fo + 0x100, str_usecs_va, pl_usecs_va)
        struct.pack_into("<QQ", img, pl_data_fo + 0x150, str_secs_va, pl_secs_va)

        self.assertEqual(
            gen_vma2_kpi.find_pl031_monotonicclock_handlers(bytes(img), {}),
            (pl_usecs_va, pl_secs_va),
        )

        # Corrupt first instruction (not bti c) -> must fail loudly
        bad1 = bytearray(img)
        struct.pack_into("<I", bad1, text_fo + (pl_usecs_va - text_va), 0xD503201F)
        with self.assertRaisesRegex(RuntimeError, "bti c"):
            gen_vma2_kpi.find_pl031_monotonicclock_handlers(bytes(bad1), {})

        # Corrupt second instruction (not pacibsp) -> must fail loudly
        bad2 = bytearray(img)
        struct.pack_into("<I", bad2, text_fo + (pl_secs_va - text_va) + 4, 0xD503201F)
        with self.assertRaisesRegex(RuntimeError, "pacibsp"):
            gen_vma2_kpi.find_pl031_monotonicclock_handlers(bytes(bad2), {})

    def test_resolves_shared_fileset_via_pl031_symbols(self) -> None:
        base = gen_vma2_kpi.VIRT_BASE
        text_va, text_fo, text_sz = base + 0x1000, 0x1000, 0x1000
        data_va, data_fo, data_sz = base + 0x2000, 0x2000, 0x1000
        pl_usecs_va, pl_secs_va = text_va + 0x200, text_va + 0x240
        str_usecs_va, str_secs_va = data_va + 0x10, data_va + 0x40
        oid_usecs_va, oid_secs_va = data_va + 0x100, data_va + 0x180

        top_lcs = _seg_cmd(b"__TEXT_EXEC", text_va, text_fo, text_sz) + _seg_cmd(
            b"__DATA", data_va, data_fo, data_sz
        )
        img = bytearray(0x3000)
        img[: 32 + len(top_lcs)] = _macho_header(2, len(top_lcs)) + top_lcs

        for va in (pl_usecs_va, pl_secs_va):
            struct.pack_into("<II", img, text_fo + (va - text_va), gen_vma2_kpi.INSN_BTI_C, gen_vma2_kpi.INSN_PACIBSP)
        img[data_fo + 0x10 : data_fo + 0x10 + 21] = b"monotonicclock_usecs\x00"
        img[data_fo + 0x40 : data_fo + 0x40 + 15] = b"monotonicclock\x00"
        struct.pack_into("<QQ", img, data_fo + 0x100 + 0x28, str_usecs_va, pl_usecs_va)
        struct.pack_into("<QQ", img, data_fo + 0x180 + 0x28, str_secs_va, pl_secs_va)

        syms = {
            gen_vma2_kpi.PL031_SYSCTL_SPECS[0][1]: oid_usecs_va,
            gen_vma2_kpi.PL031_SYSCTL_SPECS[0][2]: pl_usecs_va,
            gen_vma2_kpi.PL031_SYSCTL_SPECS[1][1]: oid_secs_va,
            gen_vma2_kpi.PL031_SYSCTL_SPECS[1][2]: pl_secs_va,
        }
        self.assertEqual(
            gen_vma2_kpi.find_pl031_monotonicclock_handlers(bytes(img), syms),
            (pl_usecs_va, pl_secs_va),
        )

        # Mismatched oid_name must fail loudly
        bad_str = bytearray(img)
        bad_str[data_fo + 0x10 : data_fo + 0x10 + 4] = b"xxxx"
        with self.assertRaisesRegex(RuntimeError, "oid_name mismatch"):
            gen_vma2_kpi.find_pl031_monotonicclock_handlers(bytes(bad_str), syms)

    def test_patch_b_hook_and_reinject(self) -> None:
        base = build_malum_kext.VIRT_BASE
        target_va = base + 0x1000
        hook_va = build_malum_kext.KEXT_RX2_VA + 0x120
        kc = bytearray(0x2000)
        struct.pack_into("<II", kc, 0x1000, gen_vma2_kpi.INSN_BTI_C, gen_vma2_kpi.INSN_PACIBSP)

        build_malum_kext.patch_b_hook(kc, target_va, hook_va, "pl031_test", expected=(gen_vma2_kpi.INSN_BTI_C,))
        w0, w1 = struct.unpack_from("<II", kc, 0x1000)
        self.assertEqual(w0, build_malum_kext.enc_b(target_va, hook_va))
        self.assertEqual(w1, gen_vma2_kpi.INSN_PACIBSP)

        # Re-patching to another RX2 address must succeed (idempotent re-injection)
        hook_va2 = build_malum_kext.KEXT_RX2_VA + 0x240
        build_malum_kext.patch_b_hook(kc, target_va, hook_va2, "pl031_test", expected=(gen_vma2_kpi.INSN_BTI_C,))
        self.assertEqual(struct.unpack_from("<I", kc, 0x1000)[0], build_malum_kext.enc_b(target_va, hook_va2))

        # Unexpected instruction must fail loudly
        struct.pack_into("<I", kc, 0x1000, 0xD503201F)
        with self.assertRaisesRegex(RuntimeError, "Unexpected instruction"):
            build_malum_kext.patch_b_hook(kc, target_va, hook_va, "pl031_test", expected=(gen_vma2_kpi.INSN_BTI_C,))


class TestClockSleepWiring(unittest.TestCase):
    def test_board_toml_and_link_roots(self) -> None:
        board = (PI / "board.toml").read_text()
        self.assertEqual(board.count('"clock_sleep_pi5.cpp"'), 3)
        self.assertIn("malum_monotonicclock_usecs_hook", build_malum_kext.link_roots())
        self.assertIn("malum_monotonicclock_hook", build_malum_kext.link_roots())

    def test_synthetic_kpi_exports_new_symbols(self) -> None:
        with tempfile.TemporaryDirectory() as td:
            out_dir = Path(td)
            subprocess.run(
                [sys.executable, str(ROOT / "core/kext/gen_vma2_kpi.py"), "--synthetic", "--out-dir", str(out_dir)],
                check=True,
                capture_output=True,
                text=True,
            )
            ld_text = (out_dir / "vma2_kpi_addrs.ld").read_text()
            for sym in (
                "kpi_sysctl_handle_opaque",
                "kpi_pl031_monotonicclock_usecs_body",
                "kpi_pl031_monotonicclock_body",
            ):
                self.assertIn(f"PROVIDE({sym} =", ld_text)


if __name__ == "__main__":
    unittest.main()
