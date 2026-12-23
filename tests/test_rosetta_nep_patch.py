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


STRUCT, DATA = 0x10000, 0x200000  # the emitter's buffer struct {data, size, cap} and its data


def run_hook(words, base, w1, emitter, emitted=()):
    """Run from `base` until the branch back; return (w1, address branched to).

    x0 points at a buffer holding `emitted`; x8-x10, x16, x17 and NZCV start random.
    """
    mem = {STRUCT: DATA, STRUCT + 8: 4 * len(emitted), STRUCT + 16: 0x10000}
    mem32 = {DATA + 4 * i: v for i, v in enumerate(emitted)}
    reg = {0: STRUCT, 1: w1}
    for r in (8, 9, 10, 16, 17):
        reg[r] = random.getrandbits(64)
    nzcv = random.getrandbits(4)
    pc = base

    def r32(n):
        return 0 if n == 31 else reg[n] & MASK32

    def sub_flags(a, b):
        res = (a - b) & MASK32
        n, z, c = res >> 31, int(res == 0), int(a >= b)
        v = int(((a ^ b) & (a ^ res)) >> 31 & 1)
        return (n << 3) | (z << 2) | (c << 1) | v

    for _ in range(400):
        w = words[(pc - base) // 4]
        rd, rn, rm = w & 31, (w >> 5) & 31, (w >> 16) & 31
        nxt = pc + 4
        if (w & 0xFF800000) == 0x52800000:  # movz w
            reg[rd] = ((w >> 5) & 0xFFFF) << (16 * ((w >> 21) & 3))
        elif (w & 0xFF800000) == 0x72800000:  # movk w
            sh = 16 * ((w >> 21) & 3)
            reg[rd] = (r32(rd) & ~(0xFFFF << sh) & MASK32) | (((w >> 5) & 0xFFFF) << sh)
        elif (w & 0xFFE0FC00) == 0x0A000000:  # and w, w, w
            reg[rd] = r32(rn) & r32(rm)
        elif (w & 0xFFE0FC00) == 0x2A000000:  # orr w, w, w
            reg[rd] = r32(rn) | r32(rm)
        elif (w & 0xFFE0FC00) == 0x4A000000:  # eor w, w, w
            reg[rd] = r32(rn) ^ r32(rm)
        elif (w & 0xFFE0FC00) == 0x0B000000:  # add w, w, w
            reg[rd] = (r32(rn) + r32(rm)) & MASK32
        elif (w & 0xFFE0FC1F) == 0x6B00001F:  # cmp w, w
            nzcv = sub_flags(r32(rn), r32(rm))
        elif (w & 0xFFC00000) == 0x71000000:  # subs / cmp w, #imm
            imm = (w >> 10) & 0xFFF
            nzcv = sub_flags(r32(rn), imm)
            if rd != 31:
                reg[rd] = (r32(rn) - imm) & MASK32
        elif (w & 0xFFC00000) == 0xD1000000:  # sub x, x, #imm
            reg[rd] = (reg[rn] - ((w >> 10) & 0xFFF)) & ((1 << 64) - 1)
        elif (w & 0xFFC00000) == 0x53000000:  # ubfm w (ubfx)
            immr, imms = (w >> 16) & 63, (w >> 10) & 63
            assert imms >= immr
            reg[rd] = (r32(rn) >> immr) & ((1 << (imms - immr + 1)) - 1)
        elif (w & 0xFFC00000) in (0x32000000, 0x12000000, 0x72000000, 0x52000000):  # orr/and/ands/eor w, w, #imm
            imm = decode_bitmask32((w >> 16) & 63, (w >> 10) & 63)
            op = w & 0xFFC00000
            res = r32(rn) | imm if op == 0x32000000 else r32(rn) ^ imm if op == 0x52000000 else r32(rn) & imm
            if op == 0x72000000:
                nzcv = ((res >> 31) << 3) | (int(res == 0) << 2)
            if rd != 31:
                reg[rd] = res
        elif (w & 0xFFE0FC00) == 0x1AC02400:  # lsr w, w, w
            reg[rd] = r32(rn) >> (r32(rm) & 31)
        elif (w & 0xFFC00000) == 0xA9400000:  # ldp x, x, [x, #imm]
            imm = ((w >> 15) & 0x7F) * 8
            reg[rd] = mem[reg[rn] + imm]
            reg[(w >> 10) & 31] = mem[reg[rn] + imm + 8]
        elif (w & 0xFFE0FC00) == 0xB8606800:  # ldr w, [x, x]
            reg[rd] = mem32[reg[rn] + reg[rm]]
        elif (w & 0x7F000000) == 0x34000000:  # cbz w/x
            off = ((w >> 5) & 0x7FFFF) << 2
            off -= (off & 0x100000) << 1
            if (reg[rd] if w >> 31 else r32(rd)) == 0:
                nxt = pc + off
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
                return r32(1), pc + off
            nxt = pc + off
        else:
            raise AssertionError(f"interpreter: unhandled {w:08x} at {pc:#x}")
        pc = nxt
    raise AssertionError("hook did not return")


def model(w, emitted=()):
    return rp.mark_pf_read(rp.mark_word(w), list(emitted))


def old_patched(data, words=rp.CAVE_WORDS_V1):
    """`data` as an earlier version of the script left it, and as this one patches it."""
    new, _, emitter, cave = rp.patch_bytes(data)
    out = bytearray(new)
    out[cave : cave + 4 * len(rp.CAVE_WORDS)] = bytes(4 * len(rp.CAVE_WORDS))
    old = rp.cave_bytes(cave, emitter, words)
    out[cave : cave + len(old)] = old
    return bytes(out), new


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

    def test_check_exit_codes(self):
        with tempfile.TemporaryDirectory() as td, contextlib.redirect_stdout(io.StringIO()):
            f = Path(td) / "lib"
            f.write_bytes(build_macho())
            self.assertEqual(rp.main(["--check", str(f)]), 2)
            f.write_bytes(old_patched(build_macho())[0])
            self.assertEqual(rp.main(["--check", str(f)]), 2)
            self.assertEqual(f.read_bytes(), old_patched(build_macho())[0])  # --check writes nothing

    def test_upgrade_first_version(self):
        old, want = old_patched(build_macho())
        self.assertEqual(rp.plan(old)[0], "patched-v1")
        new, state, _, _ = rp.patch_bytes(old)
        self.assertEqual(state, "patched-v1")
        self.assertEqual(new, want)
        with tempfile.TemporaryDirectory() as td, contextlib.redirect_stdout(io.StringIO()):
            f = Path(td) / "lib"
            f.write_bytes(old)
            self.assertEqual(rp.main([str(f)]), 0)
            self.assertEqual(f.read_bytes(), want)
            self.assertFalse((Path(td) / "lib.nep-orig").exists())  # the backup is of an original only
        # Something after the old hook where the new one needs room.
        junk = bytearray(old)
        _, _, _, cave = rp.plan(old)
        junk[cave + 4 * len(rp.CAVE_WORDS) - 4] = 0xAA
        with self.assertRaisesRegex(rp.PatchError, "earlier version"):
            rp.patch_bytes(bytes(junk))
        old, want = old_patched(build_macho(), rp.CAVE_WORDS_V2)
        self.assertEqual(rp.plan(old)[0], "patched-v2")
        self.assertEqual(rp.patch_bytes(old)[0], want)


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
                [(0x1E200800, 0x0040F3FF), (0x1E204000, 0x005F83FF), (0x5E20E400, 0x20DF03FF), (0x4EA1D800, 0x304133FF),
                 (0, MASK32)]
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
            self.assertEqual(got, model(w), f"{w:08x}")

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
        self.assertEqual(m(0x4EA1D801), 0x0EE1D801)  # frecpe v1.4s, v0.4s
        self.assertEqual(m(0x6EA1D801), 0x2EE1D801)  # frsqrte v1.4s, v0.4s
        self.assertEqual(m(0x5EA1D818), 0x5EA1E818)  # frecpe s24, s0
        self.assertEqual(m(0x7EA1D818), 0x7EA1E818)  # frsqrte s24, s0
        self.assertEqual(m(0x4EE1D801), 0x4EE1D801)  # frecpe v1.2d, v0.2d
        self.assertEqual(m(0x0EA1D801), 0x0EA1D801)  # frecpe v1.2s, v0.2s
        self.assertEqual(m(0x1E604000), 0x1E604000)  # fmov d0, d0
        self.assertEqual(m(0x1E616800), 0x1E616800)  # fmaxnm d0, d0, d1

    def pf_contexts(self):
        """(word, words emitted before it): PF reads with and without an MRS NZCV close enough before them."""
        rnd = random.Random(11)
        out = []
        for _ in range(4000):
            w = rnd.choice((0x531A6800, 0x131A6800, 0xD35A6800, 0x935A6800)) | rnd.getrandbits(10)
            rn = (w >> 5) & 31
            ctx = [rnd.getrandbits(32) for _ in range(rnd.randrange(0, 7))]
            for i in range(len(ctx)):
                if rnd.random() < 0.3:
                    ctx[i] = (ctx[i] & ~31) | rn  # writes Wn (or has it in the Rt field)
                elif rnd.random() < 0.3:
                    ctx[i] = rp.MRS_NZCV | rnd.choice((rn, rn, rnd.getrandbits(5)))
            out.append((w, ctx))
        return out

    def test_hook_pf_rule_matches_model(self):
        words, cave, emitter = self.words()
        rewritten = 0
        for w, ctx in self.pf_contexts():
            got, ret = run_hook(words, cave, w, emitter, ctx)
            self.assertEqual(ret, emitter + 4)
            want = model(w, ctx)
            self.assertEqual(got, want, f"{w:08x} after {[f'{c:08x}' for c in ctx]}")
            rewritten += want != w
        self.assertGreater(rewritten, 500)
        # Other words never look at the buffer.
        for w in self.sample()[:2000]:
            self.assertEqual(run_hook(words, cave, w, emitter, [rp.MRS_NZCV | ((w >> 5) & 31)])[0], model(w))

    def test_known_pf_reads(self):
        m = rp.mark_pf_read
        mrs_x24 = 0xD53B4218
        # jp/jnp/setp: mrs x24, nzcv; ubfx w24, w24, #26, #1 -> #28
        self.assertEqual(m(0x531A6B18, [mrs_x24]), 0x531C7318)
        # lahf: mrs x24, nzcv; ubfx w23, w24, #27, #1; bfi w22, w23, #4, #1; ubfx w23, w24, #26, #1
        self.assertEqual(m(0x531A6B17, [mrs_x24, 0x531B6B17, 0x331C02F6]), 0x531C7317)
        self.assertEqual(m(0x531B6B17, [mrs_x24]), 0x531B6B17)  # AF (bit 27) stays
        self.assertEqual(m(0x531A6B18, []), 0x531A6B18)  # nothing emitted yet
        self.assertEqual(m(0x531A6B18, [0xD53B4217]), 0x531A6B18)  # NZCV went to another register
        self.assertEqual(m(0x531A6B18, [mrs_x24, 0x52800018]), 0x531A6B18)  # mov w24, #0 in between
        self.assertEqual(m(0x531A6B18, [mrs_x24] + [0xD503201F] * 4), 0x531A6B18)  # too far back
        self.assertEqual(m(0x531A6B18, [mrs_x24] + [0xD503201F] * 3), 0x531C7318)
        # cmovp: mrs x22, nzcv; sbfx x22, x22, #26, #1 -> #28 (and the W / UBFX X forms)
        self.assertEqual(m(0x935A6AD6, [0xD53B4216]), 0x935C72D6)
        self.assertEqual(m(0x131A6AD6, [0xD53B4216]), 0x131C72D6)
        self.assertEqual(m(0xD35A6AD6, [0xD53B4216]), 0xD35C72D6)
        self.assertEqual(m(0x331A6AD6, [0xD53B4216]), 0x331A6AD6)  # BFXIL: not a PF read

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
