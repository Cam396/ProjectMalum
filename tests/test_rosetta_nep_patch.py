"""rosetta_nep_patch.py on synthetic Mach-O files, and its hook code run through a small AArch64 interpreter."""
from pathlib import Path
import contextlib
import io
import random
import re
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "malum-xlate"))
import rosetta_nep_patch as rp  # noqa: E402

MASK32 = 0xFFFFFFFF


def build_macho(n_emitters=1, cave_room=0x400, junk_in_cave=False, fat=False):
    """A thin (or universal) arm64 MH_DYLIB: __TEXT = header + __text (filler, the emitter) + zero padding."""
    filler = [0xD503201F] * 64  # nop
    body = []
    for i in range(n_emitters):
        words = [w if w is not None else 0x94000000 | (0x100 + i) for w in rp.EMIT_WORD]
        body += filler + words
    body += filler
    text_off = 0x1000
    text = struct.pack(f"<{len(body)}I", *body)
    seg_size = text_off + len(text) + cave_room
    sect = struct.pack("<16s16sQQIIIIIIII", b"__text", b"__TEXT", text_off, len(text), text_off, 2, 0, 0, 0x80000400,
                       0, 0, 0)
    seg = struct.pack("<II16sQQQQiiII", 0x19, 72 + 80, b"__TEXT", 0, seg_size, 0, seg_size, 5, 5, 1, 0) + sect
    hdr = struct.pack("<IiiIIIII", rp.MH_MAGIC_64, rp.CPU_TYPE_ARM64, 0, 6, 1, len(seg), 0, 0)
    data = bytearray(seg_size)
    data[: len(hdr) + len(seg)] = hdr + seg
    data[text_off : text_off + len(text)] = text
    if junk_in_cave:
        data[(text_off + len(text) + 15) & ~15] = 0xAA
    if not fat:
        return bytes(data)
    head = struct.pack(">II", rp.FAT_MAGIC, 2)
    head += struct.pack(">iiIII", 0x01000007, 3, 0x4000, 0x10, 14)  # x86_64 placeholder slice
    head += struct.pack(">iiIII", rp.CPU_TYPE_ARM64, 0, 0x8000, len(data), 14)
    out = bytearray(0x8000 + len(data))
    out[: len(head)] = head
    out[0x8000:] = data
    return bytes(out)


# ---- a tiny AArch64 interpreter covering the instructions in the hook ----


def decode_bitmask32(immr, imms):
    length = 5
    while length >= 0 and not (~imms >> length) & 1:
        length -= 1
    esize = 1 << length
    s, r = imms & (esize - 1), immr & (esize - 1)
    welem = (1 << (s + 1)) - 1
    welem = ((welem >> r) | (welem << (esize - r))) & ((1 << esize) - 1)
    out = 0
    for i in range(0, 32, esize):
        out |= welem << i
    return out & MASK32


def run_hook(words, base, w1, emitter):
    """Run from `base` until the branch back; return (w1, address branched to). x16/x17/NZCV start random."""
    reg = {1: w1, 16: random.getrandbits(32), 17: random.getrandbits(32)}
    nzcv = random.getrandbits(4)
    pc = base
    for _ in range(200):
        w = words[(pc - base) // 4]
        rd, rn, rm = w & 31, (w >> 5) & 31, (w >> 16) & 31
        nxt = pc + 4

        def sub_flags(a, b):
            res = (a - b) & MASK32
            n, z, c = res >> 31, int(res == 0), int(a >= b)
            v = int(((a ^ b) & (a ^ res)) >> 31 & 1)
            return (n << 3) | (z << 2) | (c << 1) | v

        if (w & 0xFF800000) == 0x52800000:  # movz w
            reg[rd] = ((w >> 5) & 0xFFFF) << (16 * ((w >> 21) & 3))
        elif (w & 0xFF800000) == 0x72800000:  # movk w
            sh = 16 * ((w >> 21) & 3)
            reg[rd] = (reg[rd] & ~(0xFFFF << sh) & MASK32) | (((w >> 5) & 0xFFFF) << sh)
        elif (w & 0xFFE0FC00) == 0x0A000000:  # and w, w, w
            reg[rd] = reg[rn] & reg[rm]
        elif (w & 0xFFE0FC1F) == 0x6B00001F:  # cmp w, w
            nzcv = sub_flags(reg[rn], reg[rm])
        elif (w & 0xFFC0001F) == 0x7100001F:  # cmp w, #imm
            nzcv = sub_flags(reg[rn], (w >> 10) & 0xFFF)
        elif (w & 0xFFC00000) == 0x53000000:  # ubfm w (ubfx)
            immr, imms = (w >> 16) & 63, (w >> 10) & 63
            assert imms >= immr
            reg[rd] = (reg[rn] >> immr) & ((1 << (imms - immr + 1)) - 1)
        elif (w & 0xFFC00000) in (0x32000000, 0x12000000):  # orr/and w, w, #imm
            imm = decode_bitmask32((w >> 16) & 63, (w >> 10) & 63)
            reg[rd] = (reg[rn] | imm) if (w & 0xFFC00000) == 0x32000000 else (reg[rn] & imm)
        elif (w & 0xFFE0FC00) == 0x1AC02400:  # lsr w, w, w
            reg[rd] = reg[rn] >> (reg[rm] & 31)
        elif (w & 0x7E000000) == 0x36000000:  # tbz/tbnz
            bit = ((w >> 31) << 5) | ((w >> 19) & 31)
            off = ((w >> 5) & 0x3FFF) << 2
            off -= (off & 0x8000) << 1
            if ((reg[rd] >> bit) & 1) == ((w >> 24) & 1):
                nxt = pc + off
        elif (w & 0xFF000010) == 0x54000000:  # b.cond
            off = ((w >> 5) & 0x7FFFF) << 2
            off -= (off & 0x100000) << 1
            cond = w & 15
            z, c = (nzcv >> 2) & 1, (nzcv >> 1) & 1  # the hook only uses eq/ne, hs/lo, hi/ls
            taken = {0: z, 1: not z, 2: c, 3: not c, 8: c and not z, 9: not (c and not z)}[cond]
            if taken:
                nxt = pc + off
        elif w == rp.EMIT_WORD_FIRST:  # stp x20, x19, [sp, #-0x20]!: the displaced instruction, no state here
            pass
        elif (w & 0xFC000000) == 0x14000000:  # b
            off = (w & 0x3FFFFFF) << 2
            off -= (off & (1 << 27)) << 1
            if not base <= pc + off < base + 4 * len(words):
                return reg[1], pc + off
            nxt = pc + off
        else:
            raise AssertionError(f"interpreter: unhandled {w:08x} at {pc:#x}")
        pc = nxt
    raise AssertionError("hook did not return")


class TestPatch(unittest.TestCase):
    def test_patch_and_idempotence(self):
        data = build_macho()
        new, state, emitter, cave = rp.patch_bytes(data)
        self.assertEqual(state, "unpatched")
        self.assertEqual(len(new), len(data))
        (first,) = struct.unpack_from("<I", new, emitter)
        self.assertEqual(first, rp.branch(emitter, cave))
        self.assertEqual(new[cave : cave + 4 * len(rp.CAVE_WORDS)], rp.cave_bytes(cave, emitter))
        self.assertEqual(cave % 16, 0)
        # Only the emitter's first word and the hook changed.
        diff = [i for i in range(len(data)) if data[i] != new[i]]
        self.assertTrue(all(emitter <= i < emitter + 4 or cave <= i < cave + 4 * len(rp.CAVE_WORDS) for i in diff))
        again, state2, _, _ = rp.patch_bytes(new)
        self.assertEqual(state2, "patched")
        self.assertEqual(again, new)

    def test_universal_file(self):
        data = build_macho(fat=True)
        new, state, emitter, cave = rp.patch_bytes(data)
        self.assertEqual(state, "unpatched")
        self.assertEqual(new[:0x8000], data[:0x8000])
        (first,) = struct.unpack_from("<I", new, 0x8000 + emitter)
        self.assertEqual(first, rp.branch(emitter, cave))

    def test_refusals(self):
        for data, msg in (
            (build_macho(n_emitters=0), "exactly one"),
            (build_macho(n_emitters=2), "exactly one"),
            (build_macho(cave_room=0), "no room"),
            (build_macho(junk_in_cave=True), "not empty"),
            (b"\x7fELF" + bytes(60), "not an arm64"),
        ):
            with self.assertRaisesRegex(rp.PatchError, msg):
                rp.patch_bytes(data)
        data = bytearray(build_macho())
        _, _, emitter, _ = rp.plan(bytes(data))
        struct.pack_into("<I", data, emitter, 0x14000010)  # some other branch
        with self.assertRaisesRegex(rp.PatchError, "neither"):
            rp.patch_bytes(bytes(data))

    def test_cli_in_place(self):
        with tempfile.TemporaryDirectory() as td, contextlib.redirect_stdout(io.StringIO()):
            f = Path(td) / "libRosettaAot.dylib"
            f.write_bytes(build_macho())
            f.chmod(0o755)
            self.assertEqual(rp.main([str(f)]), 0)
            self.assertTrue((Path(td) / "libRosettaAot.dylib.nep-orig").exists())
            self.assertEqual(rp.main(["--check", str(f)]), 0)
            self.assertEqual(f.stat().st_mode & 0o777, 0o755)
            self.assertEqual(rp.plan(f.read_bytes())[0], "patched")
            self.assertEqual(rp.main([str(f)]), 0)  # already patched: no change
            self.assertEqual((Path(td) / "libRosettaAot.dylib.nep-orig").read_bytes(), build_macho())


class TestHook(unittest.TestCase):
    def words(self):
        data = rp.patch_bytes(build_macho())[0]
        _, _, emitter, cave = rp.plan(data)
        n = len(rp.CAVE_WORDS)
        return list(struct.unpack_from(f"<{n}I", data, cave)), cave, emitter

    def sample(self):
        rnd = random.Random(7)
        out = []
        for _ in range(20000):
            base, spread = rnd.choice(
                [(0x1E200800, 0x0040F3FF), (0x1E204000, 0x005F83FF), (0x5E20E400, 0x20DF03FF), (0, MASK32)]
            )
            out.append(base | (rnd.getrandbits(32) & spread))
        # The words Rosetta emits for addsd/minsd/sqrtsd/cmpltsd and a few that must stay.
        out += [0x1E612800, 0x1E615800, 0x1E61C000, 0x1E654000, 0x7EE1E400, 0x5E61E401, 0x1E604000, 0x1E61C318]
        return out

    def test_hook_matches_model(self):
        words, cave, emitter = self.words()
        for w in self.sample():
            got, ret = run_hook(words, cave, w, emitter)
            self.assertEqual(ret, emitter + 4)
            self.assertEqual(got, rp.mark_word(w), f"{w:08x}")

    def test_known_words(self):
        m = rp.mark_word
        self.assertEqual(m(0x1E612800), 0x9E612800)  # fadd d0, d0, d1
        self.assertEqual(m(0x1E615800), 0x9E615800)  # fmin d0, d0, d1
        self.assertEqual(m(0x1E61C000), 0x9E61C000)  # fsqrt d0, d0
        self.assertEqual(m(0x1E654000), 0x9E654000)  # frintm d0, d0
        self.assertEqual(m(0x1E61C301), 0x1E61C301)  # fsqrt d1, d24: Rd != Rn
        self.assertEqual(m(0x7EE1E401), 0x5EE1EC01)  # fcmgt d1, d0, d1 (cmpltsd xmm1, xmm0... Rd == Rm)
        self.assertEqual(m(0x7EE0E401), 0x7EE0E401)  # fcmgt d1, d0, d0: Rd != Rm
        self.assertEqual(m(0x7E61E401), 0x5E61EC01)  # fcmge d1, d0, d1
        self.assertEqual(m(0x5E61E421), 0x5EE1E421)  # fcmeq d1, d1, d1
        self.assertEqual(m(0x1E604000), 0x1E604000)  # fmov d0, d0
        self.assertEqual(m(0x1E616800), 0x1E616800)  # fmaxnm d0, d0, d1

    @unittest.skipUnless(shutil.which("aarch64-linux-gnu-as"), "no AArch64 assembler")
    def test_asm_source_matches_words(self):
        src = ".text\nemit_word:\n    nop\n    nop\ncave:\n" + rp.CAVE_ASM
        with tempfile.TemporaryDirectory() as td:
            (Path(td) / "c.S").write_text(src)
            subprocess.run(["aarch64-linux-gnu-as", "-o", f"{td}/c.o", f"{td}/c.S"], check=True)
            dis = subprocess.run(["aarch64-linux-gnu-objdump", "-d", f"{td}/c.o"], capture_output=True, text=True,
                                 check=True).stdout
        words = [int(m, 16) for m in re.findall(r"^\s*[0-9a-f]+:\s+([0-9a-f]{8})\s", dis, re.M)][2:]
        self.assertEqual(words[:-1], rp.CAVE_WORDS[:-1])
        self.assertEqual(words[-1], rp.branch(8 + 4 * (len(words) - 1), 4))


if __name__ == "__main__":
    unittest.main()
