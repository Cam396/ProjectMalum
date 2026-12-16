"""Host unit tests for V3D GPU kernel helpers, service class, userspace helpers, and metallib."""

import hashlib
import importlib.util
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TESTS = Path(__file__).resolve().parent
REPO = TESTS.parent


def _load_metallib():
    spec = importlib.util.spec_from_file_location("metallib", REPO / "malum-metal/tools/metallib.py")
    mod = importlib.util.module_from_spec(spec)
    assert spec.loader is not None
    spec.loader.exec_module(mod)
    return mod


def _make_synthetic_mtlb(name: str, bitcode: bytes) -> bytes:
    digest = hashlib.sha256(bitcode).digest()
    tags = bytearray()
    name_b = name.encode() + b"\0"
    tags += b"NAME" + struct.pack("<H", len(name_b)) + name_b
    tags += b"TYPE" + struct.pack("<HB", 1, 2)
    tags += b"HASH" + struct.pack("<H", len(digest)) + digest
    tags += b"OFFT" + struct.pack("<HQQQ", 24, 0, 0, 0)
    tags += b"MDSZ" + struct.pack("<HQ", 8, len(bitcode))
    tags += b"VERS" + struct.pack("<HHHHH", 8, 2, 6, 3, 1)
    tags += b"ENDT"
    fl = struct.pack("<II", 1, 4 + len(tags)) + bytes(tags)
    fl_off = 88
    bc_off = fl_off + len(fl)
    total = bc_off + len(bitcode)
    hdr = b"MTLB" + struct.pack("<HHHHHH", 0, 1, 2, 0, 0, 0)
    hdr += struct.pack("<QQQQQQQQQ", total, fl_off, len(fl), bc_off, 0, bc_off, 0, bc_off, len(bitcode))
    return hdr + fl + bitcode


class TestGpuKernelAndUserspace(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.gpu_exe = Path(tmp.name) / "gpu_driver"
        cls.svc_exe = Path(tmp.name) / "gpu_service_driver"
        subprocess.run(
            [sys.executable, str(REPO / "malum-kext" / "gen_vma2_kpi.py"), "--synthetic", "--out-dir", tmp.name],
            check=True,
            capture_output=True,
        )
        subprocess.run(
            [
                cxx,
                "-std=c++20",
                "-O2",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-I",
                tmp.name,
                "-I",
                REPO / "malum-kext",
                "-I",
                REPO / "malum-metal",
                TESTS / "gpu_driver.cpp",
                "-o",
                cls.gpu_exe,
            ],
            check=True,
        )
        subprocess.run(
            [
                cxx,
                "-std=c++20",
                "-O2",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-I",
                tmp.name,
                "-I",
                REPO / "malum-kext",
                TESTS / "gpu_service_driver.cpp",
                "-o",
                cls.svc_exe,
            ],
            check=True,
        )

    def _run(self, case: str) -> None:
        subprocess.run([self.gpu_exe, case], check=True)

    def test_diagnostics(self):
        self._run("diagnostics")

    def test_page_arena_and_table(self):
        self._run("page_arena_and_table")

    def test_address_index_and_spans(self):
        self._run("address_index_and_spans")

    def test_completion_and_recovery(self):
        self._run("completion_and_recovery")

    def test_display_conversion_and_submission(self):
        self._run("display_conversion_and_submission")

    def test_userspace_helpers(self):
        self._run("userspace_helpers")

    def test_service_class_and_publication(self):
        subprocess.run([self.svc_exe], check=True)

    def test_metallib_parser(self):
        ml = _load_metallib()
        bc = b"BC\xc0\xdesynthetic-air-payload"
        blob = _make_synthetic_mtlb("test_kernel", bc)
        hdr, funcs = ml.parse(ml.find_mtlb(blob))
        self.assertEqual(len(funcs), 1)
        self.assertEqual(funcs[0]["name"], "test_kernel")
        self.assertEqual(funcs[0]["type"], 2)
        self.assertEqual(ml.function_bitcode(blob, hdr, funcs[0]), bc)

    def test_excluded_apple_shaders_absent(self):
        forbidden = (
            "mfws.c",
            "mfws.h",
            "mfws_glue.inc",
            "mfws_hdr_backdrop.inc",
            "hdr_backdrop_match.h",
            "fragment_blend.h",
            "mfcs_copy_bytes_air.h",
            "mfcs_fill_buffer_air.h",
            "mfcs_mip_air.h",
            "mfcs_mip3d_air.h",
            "qcrp_pi_constants.txt",
        )
        for p in REPO.rglob("*"):
            if ".git" in p.parts:
                continue
            self.assertNotIn(p.name, forbidden, f"Excluded file present: {p}")


    def test_v3d_hw_timeout_recovery_and_bo_retention(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            self.skipTest("no host C++ compiler")
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "v3d_hw_review_driver"
            subprocess.run(
                [sys.executable, str(REPO / "malum-kext" / "gen_vma2_kpi.py"), "--synthetic", "--out-dir", td],
                check=True,
                capture_output=True,
            )
            subprocess.run(
                [
                    cxx,
                    "-std=c++20",
                    "-O2",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-I",
                    td,
                    "-I",
                    str(REPO / "malum-kext"),
                    str(TESTS / "v3d_hw_review_driver.cpp"),
                    "-o",
                    str(exe),
                ],
                check=True,
            )
            subprocess.run([str(exe)], check=True)

    def test_v3d_service_metaclass_and_wait_seqno_outcomes(self):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            self.skipTest("no host C++ compiler")
        with tempfile.TemporaryDirectory() as td:
            exe = Path(td) / "v3d_svc_review_driver"
            subprocess.run(
                [sys.executable, str(REPO / "malum-kext" / "gen_vma2_kpi.py"), "--synthetic", "--out-dir", td],
                check=True,
                capture_output=True,
            )
            subprocess.run(
                [
                    cxx,
                    "-std=c++20",
                    "-O2",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-I",
                    td,
                    "-I",
                    str(REPO / "malum-kext"),
                    str(TESTS / "v3d_svc_review_driver.cpp"),
                    "-o",
                    str(exe),
                ],
                check=True,
            )
            subprocess.run([str(exe)], check=True)

if __name__ == "__main__":
    unittest.main()
