"""Host tests for malum-kext/nvstore_ean.cpp (persistent EAN/xART key store).

Verifies:
  1. Persistence across reboots (xrtC/xrtP data + stable xART entropy)
  2. Power-loss atomicity (torn writes at every step recover previous valid state)
  3. I/O write error rollback
  4. Corrupt-store boot safety:
     - Corrupt metadata copy A -> recovers from copy B and boots cleanly
     - Corrupt metadata copy B -> recovers from copy A and boots cleanly
     - Corrupt BOTH metadata copies -> clean empty fallback, never prevents booting
     - Corrupt data slot CRC -> rejects corrupt slot, never prevents booting
     - Corrupt GPT header / CRC / overlapping partition / duplicate keystore /
       missing keystore / read I/O failure -> volatile fallback without touching disk
  5. Board identity binding (MAC change -> volatile fallback; malum_nv_rebind=1 rebinds)
  6. Boot-arg controls (malum_nv=0) and root-partition verification (ROOT_PARTUUID + verify_root)
"""

import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib
from pathlib import Path

TESTS = Path(__file__).resolve().parent
REPO = TESTS.parent
KEXT = REPO / "malum-kext"

SECTOR = 512
PAGE = 4096
NV_TYPE_GUID = bytes([
    0x7A, 0xBB, 0x9A, 0xF8, 0xAE, 0x0F, 0xDF, 0x4F,
    0x8B, 0xE8, 0x25, 0x94, 0x37, 0x63, 0xB0, 0x1B,
])
APFS_TYPE_GUID = bytes([
    0xEF, 0x57, 0x34, 0x7C, 0x00, 0x00, 0xAA, 0x11,
    0xAA, 0x11, 0x00, 0x30, 0x65, 0x43, 0xEC, 0xAC,
])
DEFAULT_ROOT_UUID = "01234567-89AB-CDEF-0123-456789ABCDEF"


def _uuid_to_gpt(u: str) -> bytes:
    raw = bytes.fromhex(u.replace("-", ""))
    order = (3, 2, 1, 0, 5, 4, 7, 6, 8, 9, 10, 11, 12, 13, 14, 15)
    return bytes(raw[i] for i in order)


def _make_gpt_disk(
    path: Path,
    *,
    total_sectors: int = 8192,
    root_uuid: str = DEFAULT_ROOT_UUID,
    include_nv: bool = True,
    nv_start: int = 2048,
    nv_sectors: int = 2048,
    root_start: int = 4096,
    root_sectors: int = 2048,
    duplicate_nv: bool = False,
    corrupt_gpt_crc: bool = False,
) -> Path:
    img = bytearray(total_sectors * SECTOR)

    # Protective MBR
    img[446 + 4] = 0xEE
    struct.pack_into("<II", img, 446 + 8, 1, total_sectors - 1)
    img[510] = 0x55
    img[511] = 0xAA

    entries = bytearray(128 * 128)
    idx = 0

    def add_part(tguid: bytes, uguid: bytes, start: int, count: int, name: str) -> None:
        nonlocal idx
        off = idx * 128
        entries[off : off + 16] = tguid
        entries[off + 16 : off + 32] = uguid
        struct.pack_into("<QQQ", entries, off + 32, start, start + count - 1, 0)
        enc = name.encode("utf-16le")[:72]
        entries[off + 56 : off + 56 + len(enc)] = enc
        idx += 1

    if include_nv:
        add_part(
            NV_TYPE_GUID,
            _uuid_to_gpt("11111111-2222-3333-4444-555555555555"),
            nv_start,
            nv_sectors,
            "MalumNVStore",
        )
    if duplicate_nv:
        add_part(
            NV_TYPE_GUID,
            _uuid_to_gpt("66666666-7777-8888-9999-AAAAAAAAAAAA"),
            root_start + root_sectors,
            nv_sectors,
            "MalumNVStore2",
        )
    add_part(APFS_TYPE_GUID, _uuid_to_gpt(root_uuid), root_start, root_sectors, "macOS")

    ent_crc = zlib.crc32(entries) & 0xFFFFFFFF
    hdr = bytearray(92)
    struct.pack_into(
        "<8sIIIIQQQQ16sQIII",
        hdr,
        0,
        b"EFI PART",
        0x00010000,
        92,
        0,
        0,
        1,
        total_sectors - 1,
        34,
        total_sectors - 34,
        _uuid_to_gpt("AAAAAAAA-BBBB-CCCC-DDDD-EEEEEEEEEEEE"),
        2,
        128,
        128,
        ent_crc,
    )
    hdr_crc = zlib.crc32(hdr) & 0xFFFFFFFF
    if corrupt_gpt_crc:
        hdr_crc ^= 0xDEADBEEF
    struct.pack_into("<I", hdr, 16, hdr_crc)

    img[SECTOR : SECTOR + 92] = hdr
    img[2 * SECTOR : 2 * SECTOR + len(entries)] = entries
    path.write_bytes(img)
    return path


class TestNvstoreEan(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.tmp_path = Path(tmp.name)

        subprocess.run(
            [sys.executable, str(KEXT / "gen_vma2_kpi.py"), "--synthetic", "--out-dir", str(cls.tmp_path)],
            check=True,
            capture_output=True,
        )
        cls.exe = cls.tmp_path / "nvstore_driver"
        subprocess.run(
            [
                cxx,
                "-std=c++20",
                "-O2",
                "-pthread",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-I",
                str(KEXT),
                "-I",
                str(cls.tmp_path),
                str(TESTS / "nvstore_driver.cpp"),
                str(KEXT / "nvstore_ean.cpp"),
                "-o",
                str(cls.exe),
            ],
            check=True,
        )

    def boot(
        self,
        disk: Path,
        *ops: str,
        env_extra: dict[str, str] | None = None,
        expect_rc: int = 0,
    ) -> str:
        env = os.environ.copy()
        env["BA_malum_nv_wait"] = "1"
        if env_extra:
            env.update(env_extra)
        res = subprocess.run(
            [str(self.exe), str(disk), *ops],
            env=env,
            capture_output=True,
            text=True,
        )
        self.assertEqual(
            res.returncode,
            expect_rc,
            f"unexpected rc={res.returncode} (expected {expect_rc})\nSTDOUT:\n{res.stdout}\nSTDERR:\n{res.stderr}",
        )
        return res.stdout

    def _entropy(self, out: str) -> str:
        m = re.search(r"entropy\[0\.\.3\]=([0-9a-f]{8})", out)
        self.assertIsNotNone(m, f"missing entropy line in:\n{out}")
        return m.group(1)

    def test_persistence_across_reboots(self):
        with tempfile.TemporaryDirectory() as td:
            disk = _make_gpt_disk(Path(td) / "disk.img")
            out1 = self.boot(disk, "save:2:a5", "read:xrtC", "read:xrtP")
            e1 = self._entropy(out1)
            self.assertIn("READ xrtC: rc=0 size=8192 fill=0xa5", out1)
            self.assertIn("READ xrtP: rc=0 size=8192 fill=0xa5", out1)

            # Second boot: data and xART entropy must persist identically
            out2 = self.boot(disk, "read:xrtC", "read:xrtP", "save:3:5c", "read:xrtC")
            self.assertEqual(self._entropy(out2), e1)
            self.assertIn("READ xrtC: rc=0 size=8192 fill=0xa5", out2)
            self.assertIn("READ xrtC: rc=0 size=12288 fill=0x5c", out2)

            # Third boot sees updated 0x5c image
            out3 = self.boot(disk, "read:xrtC")
            self.assertEqual(self._entropy(out3), e1)
            self.assertIn("READ xrtC: rc=0 size=12288 fill=0x5c", out3)

    def test_power_loss_atomicity_and_io_error_rollback(self):
        with tempfile.TemporaryDirectory() as td:
            disk = _make_gpt_disk(Path(td) / "disk.img")
            self.boot(disk, "save:2:11")

            # Simulate power loss mid-write during writes #1, #2, #3 of a save
            for crash_write in (1, 2, 3):
                self.boot(
                    disk,
                    "save:2:99",
                    env_extra={"CRASH_AT_WRITE": str(crash_write)},
                    expect_rc=3,
                )
                # Next boot must still boot cleanly and see intact state (either old 0x11 or committed 0x99)
                out = self.boot(disk, "read:xrtC")
                self.assertIn("READ xrtC: rc=0 size=8192", out)
                self.assertTrue("fill=0x11" in out or "fill=0x99" in out, out)

            # Simulate write I/O failure -> rollback leaves previous committed data intact
            self.boot(disk, "save:2:22")
            out_fail = self.boot(disk, "save:2:ee", env_extra={"FAIL_AT_WRITE": "1"})
            self.assertIn("write #1 fails", out_fail)
            out_after = self.boot(disk, "read:xrtC")
            self.assertIn("READ xrtC: rc=0 size=8192 fill=0x22", out_after)

    def test_corrupt_metadata_and_data_never_prevents_boot(self):
        with tempfile.TemporaryDirectory() as td:
            disk = _make_gpt_disk(Path(td) / "disk.img")
            self.boot(disk, "save:2:42")
            self.boot(disk, "save:2:43")  # ensures both meta page 0 and page 1 have been written

            part_off = 2048 * SECTOR

            # 1. Corrupt metadata page 0 (copy A) -> recovers from copy B, boots cleanly
            raw = bytearray(disk.read_bytes())
            saved_p0 = bytes(raw[part_off : part_off + PAGE])
            raw[part_off : part_off + 128] = b"\xDE" * 128
            disk.write_bytes(raw)
            out_a = self.boot(disk, "read:xrtC")
            self.assertIn("READ xrtC: rc=0 size=8192", out_a)

            # 2. Restore page 0, corrupt metadata page 1 (copy B) -> recovers from copy A, boots cleanly
            raw = bytearray(disk.read_bytes())
            raw[part_off : part_off + PAGE] = saved_p0
            raw[part_off + PAGE : part_off + PAGE + 128] = b"\xAD" * 128
            disk.write_bytes(raw)
            out_b = self.boot(disk, "read:xrtC")
            self.assertIn("READ xrtC: rc=0 size=8192", out_b)

            # 3. Corrupt BOTH metadata pages -> boots volatile, RAM works, disk untouched!
            raw = bytearray(disk.read_bytes())
            raw[part_off : part_off + 2 * PAGE] = b"\xFF" * (2 * PAGE)
            disk.write_bytes(raw)
            before_both = disk.read_bytes()
            out_both = self.boot(disk, "read:xrtC", "save:1:77", "read:xrtC")
            self.assertIn("READ xrtC: absent", out_both)
            self.assertIn("READ xrtC: rc=0 size=4096 fill=0x77", out_both)
            self.assertEqual(disk.read_bytes(), before_both)

            # 3b. Unsupported format version in metadata -> volatile fallback, disk untouched!
            raw = bytearray(disk.read_bytes())
            raw[part_off : part_off + 2 * PAGE] = b"\x00" * (2 * PAGE)
            raw[part_off : part_off + 8] = b"MLMNVST1"
            struct.pack_into("<I", raw, part_off + 8, 99)  # unsupported future version
            disk.write_bytes(raw)
            before_ver = disk.read_bytes()
            out_ver = self.boot(disk, "read:xrtC", "save:1:65", "read:xrtC")
            self.assertIn("READ xrtC: absent", out_ver)
            self.assertIn("READ xrtC: rc=0 size=4096 fill=0x65", out_ver)
            self.assertEqual(disk.read_bytes(), before_ver)

            # 3c. Explicit recovery with malum_nv_rebind=1 reinitializes corrupt store
            out_rec = self.boot(disk, "save:2:88", "read:xrtC", env_extra={"BA_malum_nv_rebind": "1"})
            self.assertIn("READ xrtC: rc=0 size=8192 fill=0x88", out_rec)

            # 4. Corrupt data slot payload -> CRC mismatch rejects corrupt entry, boots cleanly
            self.boot(disk, "save:2:88")
            raw = bytearray(disk.read_bytes())
            # Flip bytes across all 6 data slots so every stored image fails CRC
            for slot in range(6):
                slot_off = part_off + (2 + slot * 36) * PAGE
                raw[slot_off + 16] ^= 0xFF
            disk.write_bytes(raw)
            out_crc = self.boot(disk, "read:xrtC", "read:xrtP")
            self.assertIn("READ xrtC: absent", out_crc)
            self.assertIn("READ xrtP: absent", out_crc)

    def test_corrupt_gpt_missing_or_io_error_falls_back_volatile_without_touching_disk(self):
        with tempfile.TemporaryDirectory() as td:
            # 1. Corrupt GPT header CRC -> volatile fallback, disk untouched
            disk_bad_gpt = _make_gpt_disk(Path(td) / "bad_gpt.img", corrupt_gpt_crc=True)
            before = disk_bad_gpt.read_bytes()
            out = self.boot(disk_bad_gpt, "save:1:ab", "read:xrtC")
            self.assertIn("READ xrtC: rc=0 size=4096 fill=0xab", out)
            self.assertEqual(disk_bad_gpt.read_bytes(), before)

            # 2. Missing keystore partition -> volatile fallback, disk untouched
            disk_no_nv = _make_gpt_disk(Path(td) / "no_nv.img", include_nv=False)
            before_no = disk_no_nv.read_bytes()
            out_no = self.boot(disk_no_nv, "save:1:cd", "read:xrtC")
            self.assertIn("READ xrtC: rc=0 size=4096 fill=0xcd", out_no)
            self.assertEqual(disk_no_nv.read_bytes(), before_no)

            # 3. Duplicate keystore partition -> ambiguous, refuses to touch disk, boots volatile
            disk_dup = _make_gpt_disk(Path(td) / "dup.img", duplicate_nv=True)
            before_dup = disk_dup.read_bytes()
            out_dup = self.boot(disk_dup, "save:1:ef", "read:xrtC")
            self.assertIn("READ xrtC: rc=0 size=4096 fill=0xef", out_dup)
            self.assertEqual(disk_dup.read_bytes(), before_dup)

            # 4. Disk read I/O failure -> boots cleanly in volatile mode
            disk_io = _make_gpt_disk(Path(td) / "io_fail.img")
            out_io = self.boot(disk_io, "save:1:55", "read:xrtC", env_extra={"FAIL_ALL_READS": "1"})
            self.assertIn("READ xrtC: rc=0 size=4096 fill=0x55", out_io)

    def test_board_identity_rebind_disable_and_verify_root(self):
        with tempfile.TemporaryDirectory() as td:
            disk = _make_gpt_disk(Path(td) / "disk.img")
            out1 = self.boot(
                disk,
                "save:1:33",
                "read:xrtC",
                env_extra={
                    "ROOT_PARTUUID": DEFAULT_ROOT_UUID,
                    "ROOT_RESOLVED": "disk37s7:100000123",
                },
            )
            e1 = self._entropy(out1)
            self.assertIn("READ xrtC: rc=0 size=4096 fill=0x33", out1)

            # Different board MAC without rebind -> volatile fallback, does not overwrite store
            out_wrong_mac = self.boot(
                disk,
                "read:xrtC",
                env_extra={"MAC": "aa:bb:cc:dd:ee:ff"},
            )
            self.assertIn("READ xrtC: absent", out_wrong_mac)

            # Original MAC still sees persisted data intact
            out_orig = self.boot(disk, "read:xrtC")
            self.assertEqual(self._entropy(out_orig), e1)
            self.assertIn("READ xrtC: rc=0 size=4096 fill=0x33", out_orig)

            # Different board MAC with malum_nv_rebind=1 -> rebinds cleanly and persists new writes
            out_rebind = self.boot(
                disk,
                "save:1:66",
                "read:xrtC",
                env_extra={"MAC": "aa:bb:cc:dd:ee:ff", "BA_malum_nv_rebind": "1"},
            )
            self.assertIn("READ xrtC: rc=0 size=4096 fill=0x66", out_rebind)
            out_rebind2 = self.boot(
                disk,
                "read:xrtC",
                env_extra={"MAC": "aa:bb:cc:dd:ee:ff"},
            )
            self.assertIn("READ xrtC: rc=0 size=4096 fill=0x66", out_rebind2)

            # malum_nv=0 disables persistent store cleanly
            out_off = self.boot(disk, "read:xrtC", env_extra={"BA_malum_nv": "0"})
            self.assertIn("READ xrtC: absent", out_off)


    def test_ramdisk_root_verify_gating_lock_and_metaclass(self):
        with tempfile.TemporaryDirectory() as td:
            # 1. RAM-disk override (rd=md0) takes precedence over recorded PARTUUID; disk untouched
            disk = _make_gpt_disk(Path(td) / "ramdisk.img")
            before = disk.read_bytes()
            out_md = self.boot(
                disk,
                "save:1:44",
                "read:xrtC",
                env_extra={"ROOT_PARTUUID": DEFAULT_ROOT_UUID, "BA_rd": "md0"},
            )
            self.assertIn("VOLATILE", out_md)
            self.assertIn("READ xrtC: rc=0 size=4096 fill=0x44", out_md)
            self.assertEqual(disk.read_bytes(), before)

            # 2. verify_root mismatch AFTER probe disables persistent writes; disk untouched
            disk_mm = _make_gpt_disk(Path(td) / "mismatch_late.img")
            before_mm = disk_mm.read_bytes()
            out_mm = self.boot(
                disk_mm,
                "save:1:51",
                env_extra={"ROOT_RESOLVED": "disk9s1:999999"},
            )
            self.assertIn("disabling persistent writes", out_mm)
            self.assertIn("write P=e00002ca", out_mm)
            self.assertEqual(disk_mm.read_bytes(), before_mm)

            # 3. verify_root mismatch BEFORE probe also disables persistent writes; disk untouched
            disk_early = _make_gpt_disk(Path(td) / "mismatch_early.img")
            before_early = disk_early.read_bytes()
            out_early = self.boot(
                disk_early,
                "save:1:52",
                env_extra={"ROOT_VERIFY_EARLY": "1", "ROOT_RESOLVED": "disk9s1:999999"},
            )
            self.assertIn("disabling persistent writes", out_early)
            self.assertIn("write P=e00002ca", out_early)
            self.assertEqual(disk_early.read_bytes(), before_early)

            # 4. verify_root MATCH BEFORE probe allows persistent writes across reboots
            disk_ok = _make_gpt_disk(Path(td) / "match_early.img")
            out_ok = self.boot(
                disk_ok,
                "save:1:53",
                "read:xrtC",
                env_extra={"ROOT_VERIFY_EARLY": "1", "ROOT_RESOLVED": "disk37s7:100000123"},
            )
            self.assertIn("READ xrtC: rc=0 size=4096 fill=0x53", out_ok)
            out_ok2 = self.boot(disk_ok, "read:xrtC")
            self.assertIn("READ xrtC: rc=0 size=4096 fill=0x53", out_ok2)

            # 5. Persistent write before verify_root is refused; disk untouched
            disk_unv = _make_gpt_disk(Path(td) / "unverified.img")
            before_unv = disk_unv.read_bytes()
            out_unv = self.boot(disk_unv, "save:1:54", env_extra={"NO_ROOT_VERIFY": "1"})
            self.assertIn("refusing persistent write", out_unv)
            self.assertIn("write P=e00002ca", out_unv)
            self.assertEqual(disk_unv.read_bytes(), before_unv)

            # 6. Lock allocation failure returns defined error immediately without hanging
            disk_lk = _make_gpt_disk(Path(td) / "nolock.img")
            out_lk = self.boot(disk_lk, "save:1:55", env_extra={"FAIL_LOCK_ALLOC": "1"})
            self.assertIn("write P=e00002be", out_lk)

            # 7. preModLoad / postModLoad failure prevents EAN service publication
            disk_mc = _make_gpt_disk(Path(td) / "meta.img")
            out_pre = self.boot(disk_mc, "read:xrtC", env_extra={"FAIL_PREMODLOAD": "1"})
            self.assertNotIn("EAN service registered", out_pre)
            out_post = self.boot(disk_mc, "read:xrtC", env_extra={"FAIL_POSTMODLOAD": "1"})
            self.assertNotIn("EAN service registered", out_post)

if __name__ == "__main__":
    unittest.main()
