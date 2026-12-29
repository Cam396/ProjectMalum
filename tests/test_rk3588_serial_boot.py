# SPDX-License-Identifier: MIT
"""Host tests for Radxa ROCK 5B (RK3588) serial-boot bring-up (PR 1).

Covers:
  - drivers/experimental/rk3588/rk3588_topology.h (Debug + Release C host test)
  - boards/experimental/rock-5b/boot/trustcache_merge.py
  - boards/experimental/rock-5b/boot/malum_pack_rk3588.py (layout, EL2, Stage-1, boot.cmd)
  - boards/experimental/rock-5b/board.toml synthetic-KPI freestanding C++20 kext build
"""
from __future__ import annotations

import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
ROCK5B_BOOT = ROOT / "boards" / "experimental" / "rock-5b" / "boot"
RK3588_DRIVERS = ROOT / "drivers" / "experimental" / "rk3588"
sys.path.insert(0, str(ROCK5B_BOOT))

import malum_pack_rk3588 as pack  # noqa: E402
import trustcache_merge as tcm  # noqa: E402


def _clean_env() -> dict[str, str]:
    env = os.environ.copy()
    env.pop("CPPFLAGS", None)
    return env


def _make_raw_tc(ver: int, entries: list[tuple[bytes, int, int, int]]) -> bytes:
    uuid = bytes(range(16))
    body = bytearray()
    for cdh, htype, flags, constraint in entries:
        assert len(cdh) == 20
        if ver == 2:
            body += cdh + struct.pack("<BBBB", htype, flags, constraint, 0)
        else:
            body += cdh + struct.pack("<BB", htype, flags)
    return struct.pack("<I", ver) + uuid + struct.pack("<I", len(entries)) + bytes(body)


def _wrap_im4p(payload: bytes) -> bytes:
    def _tlv(tag: int, val: bytes) -> bytes:
        n = len(val)
        if n < 0x80:
            lb = bytes([n])
        else:
            raw = n.to_bytes((n.bit_length() + 7) // 8, "big")
            lb = bytes([0x80 | len(raw)]) + raw
        return bytes([tag]) + lb + val

    inner = _tlv(0x16, b"IM4P") + _tlv(0x16, b"trst") + _tlv(0x16, b"test") + _tlv(0x04, payload)
    return _tlv(0x30, inner)


class Rk3588SerialBootTests(unittest.TestCase):
    def test_topology_host_c_debug_and_release(self) -> None:
        cc = shutil.which("cc") or shutil.which("clang")
        if cc is None:
            self.skipTest("host C compiler not installed")
        src = ROOT / "tests" / "rk3588_topology_host_test.c"
        with tempfile.TemporaryDirectory() as td:
            for tag, flags in (("debug", ["-O0", "-g"]), ("release", ["-O2", "-DNDEBUG"])):
                exe = Path(td) / f"rk3588_topo_{tag}"
                subprocess.run(
                    [cc, "-std=c11", "-Wall", "-Wextra", "-Werror", *flags, f"-I{RK3588_DRIVERS}",
                     str(src), "-o", str(exe)],
                    env=_clean_env(),
                    check=True,
                )
                subprocess.run([str(exe)], env=_clean_env(), check=True)

    def test_memory_layout_invariants_3g_and_12g(self) -> None:
        for gb in (3, 12):
            prof = pack.MEM_PROFILES[gb]
            intervals, top_kd, panic_pa, managed = pack.validate_memory_layout(
                el2_mem_sz=0x8000,
                img_sz=0x4000000,
                kc_vm_span=0x4000000,
                dt_sz=0x20000,
                tc_sz=0x20000,
                rd_sz=0,
                mem=prof,
            )
            self.assertEqual(panic_pa % 0x4000, 0)
            self.assertGreater(panic_pa - top_kd, 0x1000000)
            self.assertEqual(managed, prof.mem_size - pack.PANIC_SIZE)
            self.assertIn("kernelcache_vm", intervals)

        with self.assertRaises(ValueError):
            pack.check_phys_virt_alignment(0x42F08000, pack.VIRT_BASE)
        with self.assertRaises(ValueError):
            pack.validate_memory_layout(
                el2_mem_sz=pack.EL2_MAX_MEM + 1,
                img_sz=0x10000,
                kc_vm_span=0x10000,
                dt_sz=0x1000,
                tc_sz=0x1000,
                rd_sz=0,
            )
        with self.assertRaises(ValueError):
            pack.validate_memory_layout(
                el2_mem_sz=0x4000,
                img_sz=0x20000000,  # collides with EL2 stacks @ 0x4005f000
                kc_vm_span=0x10000,
                dt_sz=0x1000,
                tc_sz=0x1000,
                rd_sz=0,
            )

    def test_ramdisk_header_and_uboot_script(self) -> None:
        gpt = bytearray(0x2000)
        gpt[0x200:0x208] = b"EFI PART"
        off, magic = pack.check_ramdisk_header(bytes(gpt))
        self.assertEqual(off, 0x200)
        self.assertEqual(magic, struct.unpack("<Q", b"EFI PART")[0])

        apfs = bytearray(0x2000)
        apfs[0x20:0x24] = b"NXSB"
        off2, _ = pack.check_ramdisk_header(bytes(apfs))
        self.assertEqual(off2, 0x20)

        with self.assertRaises(ValueError):
            pack.check_ramdisk_header(bytes(0x2000))

        script = pack.render_uboot_script("kernel_rk3588.img", 0x12340, "rd.img", 0x8000)
        self.assertIn("fatload mmc 1:1 0x28000000 kernel_rk3588.img", script)
        self.assertIn("fatload mmc 1:1 0x10000000 rd.img", script)
        self.assertIn("booti 0x28000000 - ${fdtcontroladdr}", script)

    def test_trustcache_merge_sorts_dedupes_and_clears_constraints(self) -> None:
        h1 = b"\x02" * 20
        h2 = b"\x01" * 20
        tc_v2 = _wrap_im4p(_make_raw_tc(2, [(h1, 2, 0, 5)]))
        tc_v1 = _make_raw_tc(1, [(h2, 2, 0, 0), (h1, 2, 0, 0)])
        blob, count = tcm.merge_trustcaches([tc_v2, tc_v1])
        self.assertEqual(count, 2)
        self.assertEqual(struct.unpack_from("<II", blob, 0), (1, 8))
        raw = blob[8:]
        self.assertEqual(struct.unpack_from("<I", raw, 0)[0], 2)
        self.assertEqual(struct.unpack_from("<I", raw, 20)[0], 2)
        e0 = raw[24:48]
        e1 = raw[48:72]
        self.assertEqual(e0[:20], h2)
        self.assertEqual(e1[:20], h1)
        self.assertEqual(e1[22:24], b"\x00\x00")
        with self.assertRaises(ValueError):
            tcm.unwrap_trustcache_payload(b"bad")

    def test_cross_compile_el2_and_stage1_zero_rwx(self) -> None:
        if shutil.which("aarch64-linux-gnu-gcc") is None:
            self.skipTest("aarch64-linux-gnu-gcc not installed")
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            for topo_name, m0 in (("a55-1", True), ("a55-1", False), ("a76-4", False)):
                blob, memsz = pack.compile_el2(work, pack.CPU_SETS[topo_name], m0_probe=m0)
                self.assertGreater(len(blob), 2048)
                self.assertLessEqual(memsz, pack.EL2_MAX_MEM)

            for m0 in (True, False):
                s1 = pack.build_stage1(
                    total_sz=0x4000,
                    el2_off=pack.STAGE1_LIMIT,
                    el2_sz=0x2000,
                    tc_off=0x4000,
                    tc_sz=0x1000,
                    dt_off=0x5000,
                    dt_sz=0x1000,
                    off_fdt=0x100,
                    ba_off=0x6000,
                    ba_sz=0x1000,
                    kc_off=0x7000,
                    kc_sz=0x1000,
                    rd_sz=0,
                    rd_magic_off=0,
                    rd_magic_u64=0,
                    rd_crc32=0,
                    top_kd=0x48400000,
                    m0_probe=m0,
                )
                self.assertEqual(s1[0x38:0x3C], b"ARM\x64")
                self.assertLessEqual(len(s1), pack.STAGE1_LIMIT)

    def test_rock5b_experimental_kext_synthetic_compile(self) -> None:
        for tool in ("clang++", "ld.lld", "llvm-objcopy", "llvm-nm"):
            if shutil.which(tool) is None:
                self.skipTest(f"{tool} not installed")
        with tempfile.TemporaryDirectory() as td:
            out_dir = Path(td) / "rock5b-kext"
            res = subprocess.run(
                [
                    sys.executable,
                    str(ROOT / "core" / "kext" / "build_malum_kext.py"),
                    "--board",
                    "rock-5b",
                    "--experimental",
                    "--compile-only",
                    "--synthetic-kpi",
                    "--build-dir",
                    str(out_dir),
                ],
                env=_clean_env(),
                capture_output=True,
                text=True,
                check=True,
            )
            self.assertIn("Built clean C++20 suite", res.stdout)
            for forbidden in ("pi5_kext.elf", "pi5_kext_rx.bin", "pi5_kext_ro.bin", "pi5_kext_rw.bin"):
                self.assertFalse((out_dir / forbidden).exists())


if __name__ == "__main__":
    unittest.main()
