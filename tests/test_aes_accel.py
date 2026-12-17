"""Host tests for malum-kext/aes_accel.cpp (IOAESAccelerator software provider)."""

import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

TESTS = Path(__file__).resolve().parent
REPO = TESTS.parent
KEXT = REPO / "malum-kext"
XLATE = REPO / "malum-xlate"

# Minimal independent pure-Python FIPS-197 AES-256-CBC reference for cross-checking UID key path.
_SBOX = (
    0x63, 0x7C, 0x77, 0x7B, 0xF2, 0x6B, 0x6F, 0xC5, 0x30, 0x01, 0x67, 0x2B, 0xFE, 0xD7, 0xAB, 0x76,
    0xCA, 0x82, 0xC9, 0x7D, 0xFA, 0x59, 0x47, 0xF0, 0xAD, 0xD4, 0xA2, 0xAF, 0x9C, 0xA4, 0x72, 0xC0,
    0xB7, 0xFD, 0x93, 0x26, 0x36, 0x3F, 0xF7, 0xCC, 0x34, 0xA5, 0xE5, 0xF1, 0x71, 0xD8, 0x31, 0x15,
    0x04, 0xC7, 0x23, 0xC3, 0x18, 0x96, 0x05, 0x9A, 0x07, 0x12, 0x80, 0xE2, 0xEB, 0x27, 0xB2, 0x75,
    0x09, 0x83, 0x2C, 0x1A, 0x1B, 0x6E, 0x5A, 0xA0, 0x52, 0x3B, 0xD6, 0xB3, 0x29, 0xE3, 0x2F, 0x84,
    0x53, 0xD1, 0x00, 0xED, 0x20, 0xFC, 0xB1, 0x5B, 0x6A, 0xCB, 0xBE, 0x39, 0x4A, 0x4C, 0x58, 0xCF,
    0xD0, 0xEF, 0xAA, 0xFB, 0x43, 0x4D, 0x33, 0x85, 0x45, 0xF9, 0x02, 0x7F, 0x50, 0x3C, 0x9F, 0xA8,
    0x51, 0xA3, 0x40, 0x8F, 0x92, 0x9D, 0x38, 0xF5, 0xBC, 0xB6, 0xDA, 0x21, 0x10, 0xFF, 0xF3, 0xD2,
    0xCD, 0x0C, 0x13, 0xEC, 0x5F, 0x97, 0x44, 0x17, 0xC4, 0xA7, 0x7E, 0x3D, 0x64, 0x5D, 0x19, 0x73,
    0x60, 0x81, 0x4F, 0xDC, 0x22, 0x2A, 0x90, 0x88, 0x46, 0xEE, 0xB8, 0x14, 0xDE, 0x5E, 0x0B, 0xDB,
    0xE0, 0x32, 0x3A, 0x0A, 0x49, 0x06, 0x24, 0x5C, 0xC2, 0xD3, 0xAC, 0x62, 0x91, 0x95, 0xE4, 0x79,
    0xE7, 0xC8, 0x37, 0x6D, 0x8D, 0xD5, 0x4E, 0xA9, 0x6C, 0x56, 0xF4, 0xEA, 0x65, 0x7A, 0xAE, 0x08,
    0xBA, 0x78, 0x25, 0x2E, 0x1C, 0xA6, 0xB4, 0xC6, 0xE8, 0xDD, 0x74, 0x1F, 0x4B, 0xBD, 0x8B, 0x8A,
    0x70, 0x3E, 0xB5, 0x66, 0x48, 0x03, 0xF6, 0x0E, 0x61, 0x35, 0x57, 0xB9, 0x86, 0xC1, 0x1D, 0x9E,
    0xE1, 0xF8, 0x98, 0x11, 0x69, 0xD9, 0x8E, 0x94, 0x9B, 0x1E, 0x87, 0xE9, 0xCE, 0x55, 0x28, 0xDF,
    0x8C, 0xA1, 0x89, 0x0D, 0xBF, 0xE6, 0x42, 0x68, 0x41, 0x99, 0x2D, 0x0F, 0xB0, 0x54, 0xBB, 0x16,
)


def _xtime(a: int) -> int:
    return ((a << 1) ^ 0x1B) & 0xFF if (a & 0x80) else (a << 1)


def _ref_aes256_expand(key: bytes) -> list[list[int]]:
    w = [list(key[i : i + 4]) for i in range(0, 32, 4)]
    rcon = 1
    for i in range(8, 60):
        t = list(w[i - 1])
        if i % 8 == 0:
            t = [_SBOX[t[1]] ^ rcon, _SBOX[t[2]], _SBOX[t[3]], _SBOX[t[0]]]
            rcon = _xtime(rcon)
        elif i % 8 == 4:
            t = [_SBOX[b] for b in t]
        w.append([w[i - 8][j] ^ t[j] for j in range(4)])
    return [sum(w[4 * r : 4 * r + 4], []) for r in range(15)]


def _ref_aes256_enc_block(rks: list[list[int]], block: bytes) -> bytes:
    s = [block[i] ^ rks[0][i] for i in range(16)]
    for r in range(1, 15):
        s = [_SBOX[b] for b in s]
        s = [
            s[0], s[5], s[10], s[15],
            s[4], s[9], s[14], s[3],
            s[8], s[13], s[2], s[7],
            s[12], s[1], s[6], s[11],
        ]
        if r != 14:
            for c in range(4):
                a0, a1, a2, a3 = s[4 * c : 4 * c + 4]
                t = a0 ^ a1 ^ a2 ^ a3
                s[4 * c + 0] ^= t ^ _xtime(a0 ^ a1)
                s[4 * c + 1] ^= t ^ _xtime(a1 ^ a2)
                s[4 * c + 2] ^= t ^ _xtime(a2 ^ a3)
                s[4 * c + 3] ^= t ^ _xtime(a3 ^ a0)
        s = [s[i] ^ rks[r][i] for i in range(16)]
    return bytes(s)


def _ref_aes256_cbc_encrypt(key: bytes, iv: bytes, pt: bytes) -> bytes:
    rks = _ref_aes256_expand(key)
    prev = iv
    out = bytearray()
    for off in range(0, len(pt), 16):
        x = bytes(pt[off + i] ^ prev[i] for i in range(16))
        prev = _ref_aes256_enc_block(rks, x)
        out.extend(prev)
    return bytes(out)


class TestAesAccel(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            raise unittest.SkipTest("no host C++ compiler")
        cls.cxx = cxx
        tmp = tempfile.TemporaryDirectory()
        cls.addClassCleanup(tmp.cleanup)
        cls.tmp_path = Path(tmp.name)

        subprocess.run(
            [sys.executable, str(KEXT / "gen_vma2_kpi.py"), "--synthetic", "--out-dir", str(cls.tmp_path)],
            check=True,
            capture_output=True,
        )
        sys.path.insert(0, str(KEXT))
        import build_malum_kext

        build_malum_kext.gen_aes_kpi(KEXT, cls.tmp_path, Path("/nonexistent"), synthetic=True)

        cls.exe = cls.tmp_path / "aes_accel_driver"
        subprocess.run(
            [
                cxx,
                "-std=c++20",
                "-O2",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-I",
                str(KEXT),
                "-I",
                str(cls.tmp_path),
                str(TESTS / "aes_accel_driver.cpp"),
                str(KEXT / "aes_accel.cpp"),
                str(KEXT / "osmetaclass_lock.cpp"),
                "-o",
                str(cls.exe),
            ],
            check=True,
        )

    def run_case(self, name: str) -> str:
        res = subprocess.run([str(self.exe), name], check=True, capture_output=True, text=True)
        return res.stdout.strip()

    def test_nist_fips197_ecb(self):
        self.run_case("nist_ecb")

    def test_nist_sp800_38a_cbc_ctr(self):
        self.run_case("nist_cbc_ctr")

    def test_vtable_dispatch_and_uid_key(self):
        self.run_case("vtable_uid")

    def test_disable_boot_arg(self):
        self.run_case("disable_boot_arg")

    def test_metaclass_failure(self):
        self.run_case("metaclass_failure")

    def test_osmetaclass_lock_order(self):
        self.run_case("osmetaclass_lock_order")

    def test_gen_vma2_kpi_wraps_osmetaclass_and_resolves_skextlock(self):
        sys.path.insert(0, str(KEXT))
        import gen_vma2_kpi

        ld_names = {ld for ld, _ in gen_vma2_kpi.REQUIRED_KPIS}
        self.assertIn("kpi_OSMetaClass_preModLoad_raw", ld_names)
        self.assertIn("kpi_OSMetaClass_postModLoad_raw", ld_names)
        self.assertNotIn("kpi_OSMetaClass_preModLoad", ld_names)
        self.assertNotIn("kpi_OSMetaClass_postModLoad", ld_names)

        # Build a minimal synthetic ARM64 image exercising find_oskext_s_kext_lock().
        base = gen_vma2_kpi.VIRT_BASE
        buf = bytearray(0x4000)
        entry_va = base + 0x100
        wrapper_va = base + 0x200
        inner_va = base + 0x300
        lock_va = base + 0x400
        target_page = (base + 0x2000) & ~0xFFF
        expected_lock_addr = target_page + 0xB08

        def put(va: int, insn: int) -> None:
            struct.pack_into("<I", buf, va - base, insn)

        # _OSKextLoadKextWithIdentifier: B wrapper_va
        put(entry_va, 0x14000000 | (((wrapper_va - entry_va) >> 2) & 0x3FFFFFF))
        # wrapper: BL inner_va
        put(wrapper_va, 0x94000000 | (((inner_va - wrapper_va) >> 2) & 0x3FFFFFF))
        # inner: ADRP x27, target_page; LDR x0, [x27, #0xb08]; BL lock_va
        adrp_va = inner_va + 8
        page_delta = (target_page - (adrp_va & ~0xFFF)) >> 12
        immlo = page_delta & 0x3
        immhi = (page_delta >> 2) & 0x7FFFF
        put(adrp_va, 0x90000000 | (immlo << 29) | (immhi << 5) | 27)
        put(adrp_va + 4, 0xF9400000 | ((0xB08 >> 3) << 10) | (27 << 5) | 0)
        put(adrp_va + 8, 0x94000000 | (((lock_va - (adrp_va + 8)) >> 2) & 0x3FFFFFF))

        syms = {
            "_OSKextLoadKextWithIdentifier": entry_va,
            "_IORecursiveLockLock": lock_va,
        }
        self.assertEqual(gen_vma2_kpi.find_oskext_s_kext_lock(bytes(buf), syms), expected_lock_addr)

    def test_uid_key_matches_hw_crypt_software_reference(self):
        hw_crypt = (XLATE / "hw_crypt.S").read_text()
        m = re.search(r'uid_key:\s*\n\s*\.ascii\s+"([^"\\]{32})"', hw_crypt)
        self.assertIsNotNone(m)
        uid_key = m.group(1).encode("ascii")
        expected = _ref_aes256_cbc_encrypt(uid_key, bytes(range(16)), bytes(range(48))).hex()
        actual = self.run_case("dump_uid_cbc")
        self.assertEqual(actual, expected)

    def test_matches_wifi_native_wpa2_software_aes128(self):
        """Prove byte-for-byte match between aes_accel and wifi_native_wpa2.cpp software AES-128."""
        harness = self.tmp_path / "cmp_wpa2.cpp"
        harness.write_text(
            '#include <cassert>\n'
            '#include <cstdint>\n'
            '#include <cstring>\n'
            '#include "aes_accel.hpp"\n'
            '#include "wifi_native_wpa2.hpp"\n'
            'static bool accel_dec_cb(const uint8_t key[16], const uint8_t in[16], uint8_t out[16]) noexcept {\n'
            '    ravyn::aes::aes128_decrypt_block(key, in, out);\n'
            '    return true;\n'
            '}\n'
            'static void rfc3394_wrap(const uint8_t kek[16], const uint8_t *pt, size_t nblocks, uint8_t *out) {\n'
            '    uint8_t a[8] = {0xA6, 0xA6, 0xA6, 0xA6, 0xA6, 0xA6, 0xA6, 0xA6};\n'
            '    std::memcpy(out + 8, pt, nblocks * 8);\n'
            '    for (uint64_t j = 0; j < 6; ++j) {\n'
            '        for (size_t i = 1; i <= nblocks; ++i) {\n'
            '            uint8_t b_in[16], b_out[16];\n'
            '            std::memcpy(b_in, a, 8);\n'
            '            std::memcpy(b_in + 8, out + i * 8, 8);\n'
            '            assert(ravyn::aes::crypt_ecb(kek, 128, true, b_in, b_out, 16));\n'
            '            uint64_t t = nblocks * j + i;\n'
            '            std::memcpy(a, b_out, 8);\n'
            '            for (int k = 0; k < 8; ++k) a[7 - k] ^= static_cast<uint8_t>((t >> (k * 8)) & 0xFFu);\n'
            '            std::memcpy(out + i * 8, b_out + 8, 8);\n'
            '        }\n'
            '    }\n'
            '    std::memcpy(out, a, 8);\n'
            '}\n'
            'int main() {\n'
            '    for (uint32_t seed = 0; seed < 64; ++seed) {\n'
            '        uint8_t key[16], ct[16], out_accel[16], out_wpa2[16];\n'
            '        for (int i = 0; i < 16; ++i) {\n'
            '            key[i] = static_cast<uint8_t>((seed * 37 + i * 13 + 5) & 0xFFu);\n'
            '            ct[i] = static_cast<uint8_t>((seed * 71 + i * 19 + 3) & 0xFFu);\n'
            '        }\n'
            '        ravyn::aes::aes128_decrypt_block(key, ct, out_accel);\n'
            '        assert(ravyn::wifi_native::native::aes128_decrypt_block(key, ct, out_wpa2));\n'
            '        assert(std::memcmp(out_accel, out_wpa2, 16) == 0);\n'
            '        uint8_t plain[24], wrapped[32], unwrapped_a[24], unwrapped_w[24];\n'
            '        size_t len_a = 0, len_w = 0;\n'
            '        for (int i = 0; i < 24; ++i) plain[i] = static_cast<uint8_t>((seed * 53 + i * 29 + 11) & 0xFFu);\n'
            '        rfc3394_wrap(key, plain, 3, wrapped);\n'
            '        assert(ravyn::wifi_native::native::Wpa2Supplicant::aes_key_unwrap(\n'
            '            key, wrapped, sizeof(wrapped), unwrapped_a, len_a, accel_dec_cb));\n'
            '        assert(ravyn::wifi_native::native::Wpa2Supplicant::aes_key_unwrap(\n'
            '            key, wrapped, sizeof(wrapped), unwrapped_w, len_w,\n'
            '            ravyn::wifi_native::native::aes128_decrypt_block));\n'
            '        assert(len_a == sizeof(plain) && len_w == sizeof(plain));\n'
            '        assert(std::memcmp(unwrapped_a, plain, sizeof(plain)) == 0);\n'
            '        assert(std::memcmp(unwrapped_a, unwrapped_w, sizeof(plain)) == 0);\n'
            '    }\n'
            '    return 0;\n'
            '}\n'
        )
        stubs = self.tmp_path / "cmp_stubs.cpp"
        stubs.write_text(
            '#include <cstdint>\n'
            '#include "aes_kpi_slots.hpp"\n'
            '#include "vma2_kpi.hpp"\n'
            'extern "C" {\n'
            'extern const uint64_t kpi_aes_vtable[ravyn::kpi::kVtableSlotsIOAESAccelerator + 8] = {};\n'
            'extern const uint8_t kpi_aes_gMetaClass[64] = {1};\n'
            'extern const uint8_t kpi_aes_seed_table[24 * 16] = {};\n'
            'extern const uint64_t kpi_vtable_OSMetaClass[32] = {};\n'
            'void ravyn_darwin_iolog_tramp(const char *, const uint64_t *, size_t) {}\n'
            'int kpi_PE_parse_boot_argn(const char *, void *, int) { return 0; }\n'
            'void *kpi_IOMallocData(uint64_t) { return nullptr; }\n'
            'void *kpi_OSMetaClass_preModLoad(const char *) { return nullptr; }\n'
            'int kpi_OSMetaClass_postModLoad(void *) { return 0; }\n'
            'void kpi_OSMetaClass_ctor(ravyn::OSMetaClass *, const char *, const ravyn::OSMetaClass *, uint32_t) {}\n'
            'void kpi_OSMetaClass_instanceConstructed(const ravyn::OSMetaClass *) {}\n'
            'int kpi_OSKextLoadKextWithIdentifier(const char *) { return 0; }\n'
            'ravyn::IOService *kpi_IOService_getResourceService() { return nullptr; }\n'
            'bool kpi_IOService_init(ravyn::IOService *, ravyn::OSDictionary *) { return false; }\n'
            'bool kpi_IOService_attach(ravyn::IOService *, ravyn::IOService *) { return false; }\n'
            'void kpi_IORegistryEntry_setName(void *, const char *, const ravyn::IORegistryPlane *) {}\n'
            'bool kpi_IORegistryEntry_setPropStr(void *, const char *, const char *) { return false; }\n'
            'void kpi_IOService_registerService(ravyn::IOService *, uint32_t) {}\n'
            'void *kpi_IOCreateThread(void (*)(void *), void *) { return nullptr; }\n'
            'void kpi_aes_ctor(void *, const ravyn::OSMetaClass *) {}\n'
            'bool kpi_aes_start(void *, ravyn::IOService *) { return false; }\n'
            'void kpi_aes_completeAESQuantum(void *, void *) {}\n'
            'uint64_t kpi_IOMemoryDescriptor_readBytes(ravyn::IOMemoryDescriptor *, uint64_t, void *, uint64_t) { return 0; }\n'
            'uint64_t kpi_IOMemoryDescriptor_writeBytes(ravyn::IOMemoryDescriptor *, uint64_t, const void *, uint64_t) { return 0; }\n'
            '}\n'
        )
        cmp_exe = self.tmp_path / "cmp_wpa2"
        subprocess.run(
            [
                self.cxx,
                "-std=c++20",
                "-O2",
                "-Wall",
                "-Wextra",
                "-Werror",
                "-I",
                str(KEXT),
                "-I",
                str(self.tmp_path),
                str(harness),
                str(stubs),
                str(KEXT / "aes_accel.cpp"),
                str(KEXT / "wifi_native_wpa2.cpp"),
                "-o",
                str(cmp_exe),
            ],
            check=True,
        )
        subprocess.run([str(cmp_exe)], check=True)


if __name__ == "__main__":
    unittest.main()
