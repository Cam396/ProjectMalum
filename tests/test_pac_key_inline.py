"""The PAC key switches of the kernel without their hypervisor calls (inject_el1_shim.py)."""

import re
import struct
import sys
import unittest
from pathlib import Path

XLATE = Path(__file__).resolve().parent.parent / "malum-xlate"
sys.path.insert(0, str(XLATE))

import inject_el1_shim as inj  # noqa: E402


class TestPacKeyInline(unittest.TestCase):
    def setUp(self) -> None:
        self.at = inj.off(inj.PAC_KEY_FN_VA)
        self.size = 4 * len(inj.PAC_KEY_FN)
        self.kc = bytearray(b"\xa5" * (self.at + self.size + 64))
        struct.pack_into(f"<{len(inj.PAC_KEY_FN)}I", self.kc, self.at, *inj.PAC_KEY_FN)

    def test_only_the_two_calls_change(self) -> None:
        before = bytes(self.kc)
        self.assertTrue(inj.ensure_pac_key_inline(self.kc))
        changed = [i for i in range(0, len(before), 4) if before[i:i + 4] != self.kc[i:i + 4]]
        self.assertEqual(changed, [self.at + 4 * 6, self.at + 4 * 18])
        for i in changed:
            self.assertEqual(struct.unpack_from("<I", before, i)[0], inj.HVC_0)
            self.assertEqual(struct.unpack_from("<I", self.kc, i)[0], 0xD2800000)  # mov x0, #0

    def test_again(self) -> None:
        inj.ensure_pac_key_inline(self.kc)
        once = bytes(self.kc)
        self.assertFalse(inj.ensure_pac_key_inline(self.kc, allow_already_patched=True))
        with self.assertRaises(RuntimeError):
            inj.ensure_pac_key_inline(self.kc)
        self.assertEqual(self.kc, once)

    def test_other_code_is_left_alone(self) -> None:
        for patched in (False, True):
            if patched:
                inj.ensure_pac_key_inline(self.kc)
            for i in range(len(inj.PAC_KEY_FN)):
                kc = bytearray(self.kc)
                struct.pack_into("<I", kc, self.at + 4 * i, 0xD503201F)
                before = bytes(kc)
                with self.subTest(word=i, patched=patched), self.assertRaises(RuntimeError):
                    inj.ensure_pac_key_inline(kc, allow_already_patched=True)
                self.assertEqual(kc, before)

    def test_the_hypervisor_only_returns_zero(self) -> None:
        """The patch is right only as long as malum_el2.c does nothing for these calls."""
        source = (XLATE / "malum_el2.c").read_text()
        self.assertRegex(source, re.compile(
            r"\} else if \(\(fid & 0xffff0000ULL\) == 0xc1000000ULL\) \{\s*tf->x\[0\] = 0ULL;\s*\} else"))
        self.assertEqual(len(re.findall(r"0xc100[0-9a-f]{4}", source)), 1)


if __name__ == "__main__":
    unittest.main()
