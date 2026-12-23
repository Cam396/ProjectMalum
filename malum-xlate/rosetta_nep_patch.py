#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Patch your own copy of Rosetta 2's translator so x86 scalar SSE keeps the upper XMM bits on the Pi.

Rosetta translates addsd, minss, cmpltsd, sqrtsd, roundsd, cvtsd2ss and similar instructions into single AArch64
scalar FP instructions that write the XMM register in place. That is only correct in Apple's alternate FP mode,
which the Cortex-A76 doesn't have (docs/ROSETTA.md). This script hooks the translator's code emitter, the one
function every translated instruction word passes through, and changes those words into UNALLOCATED variants that
keep every register field. On the Pi they trap to the Malum EL1 shim, which computes the x86 result
(malum-xlate/nep_emulate.h). rcpps, rsqrtps and their scalar forms are marked too: they become FRECPE and FRSQRTE,
which give 8 correct bits on the A76 and 12 in Apple's mode. Nothing else changes: the translated code is the same
size and layout.

The hook also redirects Rosetta's x86 parity-flag reads. Rosetta reads PF as bit 26 of NZCV (`mrs xN, nzcv`, then
`ubfx wD, wN, #26, #1` for jp/setp/lahf/pushf, `sbfx xD, xN, #26, #1` for cmovp), a bit only Apple cores have; on
the A76 it reads 0, so `ucomisd` + `jp` never sees an unordered (NaN) compare. The hook makes such a bitfield
extract read bit 28 (the V flag) when it follows `mrs` of the same register within 4 words, and the shim's AXFLAG
emulation leaves V set after an unordered compare on translated threads (nep_emulate.h, NEP_AXFLAG).

Patch both translators:
  /Library/Apple/usr/libexec/oah/libRosettaRuntime   (JIT)
  /Library/Apple/usr/lib/libRosettaAot.dylib         (ahead-of-time translator run by oahd)

The patched files must be re-signed (--sign, macOS only, or `codesign -f -s - FILE`) and their CDHashes added to
the boot image's TrustCache (malum_pack.py --extra-bins FILE,...), and the AOT cache /var/db/oah must be cleared
so programs are translated again. Apple ships the x86 shared cache already translated: rosetta_aot_cache.py makes
those translations again. docs/ROSETTA.md has the full procedure.

The emitter is found by the shape of its code, not by address, so the script works on any Rosetta build whose
emitter is unchanged, and refuses (changing nothing) otherwise.

Usage:
  rosetta_nep_patch.py [--check] [--sign] INPUT [OUTPUT]
Without OUTPUT the file is patched in place and the original kept as INPUT.nep-orig.
"""
from __future__ import annotations

import argparse
import os
import re
import shutil
import struct
import subprocess
import sys
from dataclasses import dataclass
from pathlib import Path

CPU_TYPE_ARM64 = 0x0100000C
MH_MAGIC_64 = 0xFEEDFACF
FAT_MAGIC = 0xCAFEBABE
FAT_MAGIC_64 = 0xCAFEBABF
LC_SEGMENT_64 = 0x19

# The emitter: append the 32-bit word w1 to a {data, size, capacity} buffer at x0, growing it if needed.
#   stp x20, x19, [sp, #-0x20]! ; stp x29, x30, [sp, #0x10] ; add x29, sp, #0x10 ; mov x20, x1 ; mov x19, x0
#   ldp x8, x9, [x0] ; add x10, x8, #4 ; cmp x10, x9 ; b.lo +12 ; mov x0, x19 ; bl grow
#   ldr x8, [x19, #8] ; ldr x9, [x19] ; str w20, [x9, x8] ; ldr x8, [x19, #8] ; add x8, x8, #4
#   str x8, [x19, #8] ; ldp x29, x30, [sp, #0x10] ; ldp x20, x19, [sp], #0x20 ; ret
EMIT_WORD = [
    0xA9BE4FF4, 0xA9017BFD, 0x910043FD, 0xAA0103F4, 0xAA0003F3, 0xA940A408, 0x9100110A, 0xEB09015F,
    0x54000083, 0xAA1303E0, None, 0xF9400668, 0xF9400269, 0xB8286934, 0xF9400668, 0x91001108,
    0xF9000668, 0xA9417BFD, 0xA8C24FF4, 0xD65F03C0,
]  # fmt: skip
EMIT_WORD_FIRST = EMIT_WORD[0]

# The hook. w1 holds the word about to be emitted; x16, x17 and the flags are free at a call, and the emitter
# itself overwrites x8-x10 before reading them. It ends with the emitter's first instruction and a branch back to
# the emitter's second one.
CAVE_ASM = """\
    mov   w16, #0x0c00                // FP data-processing, 2 source: FMUL FDIV FADD FSUB FMAX FMIN (s, d)
    movk  w16, #0xffa0, lsl #16
    and   w17, w1, w16
    mov   w16, #0x0800
    movk  w16, #0x1e20, lsl #16
    cmp   w17, w16
    b.ne  1f
    ubfx  w17, w1, #12, #4
    cmp   w17, #5
    b.hi  9f
    orr   w1, w1, #0x80000000         // -> bit 31 set: UNALLOCATED
    b     9f
1:  mov   w16, #0x7c00                // FP data-processing, 1 source, Rd == Rn < 16
    movk  w16, #0xffa0, lsl #16
    and   w17, w1, w16
    mov   w16, #0x4000
    movk  w16, #0x1e20, lsl #16
    cmp   w17, w16
    b.ne  3f
    and   w16, w1, #0x1f
    ubfx  w17, w1, #5, #5
    cmp   w16, w17
    b.ne  9f
    cmp   w16, #16
    b.hs  9f
    ubfx  w17, w1, #15, #6
    cmp   w17, #15
    b.hi  9f
    mov   w16, #0xdf38                // FSQRT, FCVT, FRINTN/P/M/Z/A/X/I
    lsr   w16, w16, w17
    tbz   w16, #0, 9f
    orr   w1, w1, #0x80000000
    b     9f
3:  mov   w16, #0xfc00                // AdvSIMD scalar FCMEQ/FCMGE/FCMGT (register), Rd == Rm < 16
    movk  w16, #0xdf20, lsl #16
    and   w17, w1, w16
    mov   w16, #0xe400
    movk  w16, #0x5e20, lsl #16
    cmp   w17, w16
    b.ne  5f
    and   w16, w1, #0x1f
    ubfx  w17, w1, #16, #5
    cmp   w16, w17
    b.ne  9f
    cmp   w16, #16
    b.hs  9f
    tbnz  w1, #29, 4f
    tbnz  w1, #23, 9f
    orr   w1, w1, #0x800000           // FCMEQ -> E = 1
    b     9f
4:  and   w1, w1, #0xdfffffff         // FCMGE/FCMGT -> U = 0, opcode 11101
    orr   w1, w1, #0x800
    b     9f
5:  mov   w16, #0xfc00                // FRECPE, FRSQRTE: 8 bits on the A76, where rcpps and rsqrtps have 12
    movk  w16, #0xdfff, lsl #16
    and   w17, w1, w16
    mov   w16, #0xd800
    movk  w16, #0x4ea1, lsl #16
    cmp   w17, w16
    b.ne  2f
    eor   w1, w1, #0x40000000         // Vd.4S -> Q = 0, sz = 1
    eor   w1, w1, #0x400000
    b     9f
2:  mov   w16, #0xd800
    movk  w16, #0x5ea1, lsl #16
    cmp   w17, w16
    b.ne  8f
    eor   w1, w1, #0x3000             // Sd -> opcode 11110
    b     9f
8:  and   w17, w1, #0x3ffffc00        // UBFX/SBFX Rd, Rn, #26, #1, W or X: x86 PF from NZCV (Apple-only bit 26)
    and   w17, w17, #0xffbfffff       // sf, opc<1> and N ignored
    mov   w16, #0x6800
    movk  w16, #0x131a, lsl #16
    cmp   w17, w16
    b.ne  9f
    ldp   x8, x9, [x0]                // buffer data and size: look back at the words already emitted
    ubfx  w10, w1, #5, #5
    mov   w16, #0x4200
    movk  w16, #0xd53b, lsl #16
    orr   w10, w10, w16               // MRS Xn, NZCV
    mov   w16, #4                     // at most 4 words back
6:  cbz   x9, 9f
    sub   x9, x9, #4
    ldr   w17, [x8, x9]
    eor   w17, w17, w10
    cbz   w17, 7f
    tst   w17, #0x1f
    b.eq  9f                          // an instruction with Wn in its Rd/Rt field: leave the word alone
    subs  w16, w16, #1
    b.ne  6b
    b     9f
7:  mov   w16, #0x0800                // immr and imms 26 -> 28: read V, where the shim leaves "unordered"
    movk  w16, #0x2, lsl #16
    add   w1, w1, w16
9:  stp   x20, x19, [sp, #-0x20]!     // the emitter's first instruction
    b     emit_word + 4
"""

# CAVE_ASM assembled (tests/test_rosetta_nep_patch.py checks this against an assembler when one is installed);
# the last word is the branch back, filled in per file.
CAVE_WORDS = [
    0x52818010, 0x72BFF410, 0x0A100031, 0x52810010, 0x72A3C410, 0x6B10023F, 0x540000C1, 0x530C3C31,
    0x7100163F, 0x54000AA8, 0x32010021, 0x14000053, 0x528F8010, 0x72BFF410, 0x0A100031, 0x52880010,
    0x72A3C410, 0x6B10023F, 0x540001E1, 0x12001030, 0x53052431, 0x6B11021F, 0x54000901, 0x7100421F,
    0x540008C2, 0x530F5031, 0x71003E3F, 0x54000868, 0x529BE710, 0x1AD12610, 0x36000810, 0x32010021,
    0x1400003E, 0x529F8010, 0x72BBE410, 0x0A100031, 0x529C8010, 0x72ABC410, 0x6B10023F, 0x540001C1,
    0x12001030, 0x53105031, 0x6B11021F, 0x54000661, 0x7100421F, 0x54000622, 0x37E80081, 0x37B805E1,
    0x32090021, 0x1400002D, 0x12027821, 0x32150021, 0x1400002A, 0x529F8010, 0x72BBFFF0, 0x0A100031,
    0x529B0010, 0x72A9D430, 0x6B10023F, 0x54000081, 0x52020021, 0x520A0021, 0x14000020, 0x529B0010,
    0x72ABD430, 0x6B10023F, 0x54000061, 0x52140421, 0x1400001A, 0x12164C31, 0x12097A31, 0x528D0010,
    0x72A26350, 0x6B10023F, 0x54000281, 0xA9402408, 0x5305242A, 0x52884010, 0x72BAA770, 0x2A10014A,
    0x52800090, 0xB40001A9, 0xD1001129, 0xB8696911, 0x4A0A0231, 0x340000D1, 0x7200123F, 0x540000E0,
    0x71000610, 0x54FFFF01, 0x14000004, 0x52810010, 0x72A00050, 0x0B100021, EMIT_WORD_FIRST, None,
]  # fmt: skip

# Earlier versions of the hook: scalar FP markers only, then without the estimates. A file patched with one is
# upgraded in place: the hook sits at the same address and the new one only needs zero padding after it.
CAVE_WORDS_V1 = [
    0x52818010, 0x72BFF410, 0x0A100031, 0x52810010, 0x72A3C410, 0x6B10023F, 0x540000C1, 0x530C3C31,
    0x7100163F, 0x54000568, 0x32010021, 0x14000029, 0x528F8010, 0x72BFF410, 0x0A100031, 0x52880010,
    0x72A3C410, 0x6B10023F, 0x540001E1, 0x12001030, 0x53052431, 0x6B11021F, 0x540003C1, 0x7100421F,
    0x54000382, 0x530F5031, 0x71003E3F, 0x54000328, 0x529BE710, 0x1AD12610, 0x360002D0, 0x32010021,
    0x14000014, 0x529F8010, 0x72BBE410, 0x0A100031, 0x529C8010, 0x72ABC410, 0x6B10023F, 0x540001A1,
    0x12001030, 0x53105031, 0x6B11021F, 0x54000121, 0x7100421F, 0x540000E2, 0x37E80081, 0x37B800A1,
    0x32090021, 0x14000003, 0x12027821, 0x32150021, EMIT_WORD_FIRST, None,
]  # fmt: skip

CAVE_WORDS_V2 = [
    0x52818010, 0x72BFF410, 0x0A100031, 0x52810010, 0x72A3C410, 0x6B10023F, 0x540000C1, 0x530C3C31,
    0x7100163F, 0x540008A8, 0x32010021, 0x14000043, 0x528F8010, 0x72BFF410, 0x0A100031, 0x52880010,
    0x72A3C410, 0x6B10023F, 0x540001E1, 0x12001030, 0x53052431, 0x6B11021F, 0x54000701, 0x7100421F,
    0x540006C2, 0x530F5031, 0x71003E3F, 0x54000668, 0x529BE710, 0x1AD12610, 0x36000610, 0x32010021,
    0x1400002E, 0x529F8010, 0x72BBE410, 0x0A100031, 0x529C8010, 0x72ABC410, 0x6B10023F, 0x540001C1,
    0x12001030, 0x53105031, 0x6B11021F, 0x54000461, 0x7100421F, 0x54000422, 0x37E80081, 0x37B803E1,
    0x32090021, 0x1400001D, 0x12027821, 0x32150021, 0x1400001A, 0x12164C31, 0x12097A31, 0x528D0010,
    0x72A26350, 0x6B10023F, 0x54000281, 0xA9402408, 0x5305242A, 0x52884010, 0x72BAA770, 0x2A10014A,
    0x52800090, 0xB40001A9, 0xD1001129, 0xB8696911, 0x4A0A0231, 0x340000D1, 0x7200123F, 0x540000E0,
    0x71000610, 0x54FFFF01, 0x14000004, 0x52810010, 0x72A00050, 0x0B100021, EMIT_WORD_FIRST, None,
]  # fmt: skip

PF_UBFX_MASK, PF_UBFX = 0x3FBFFC00, 0x131A6800  # UBFX/SBFX Wd, Wn, #26, #1 and the X forms
PF_TO_V = 0x00020800  # added to it: the same extract of bit 28
MRS_NZCV = 0xD53B4200  # MRS Xt, NZCV
PF_LOOKBACK = 4


class PatchError(Exception):
    pass


def mark_pf_read(w: int, emitted: list[int]) -> int:
    """The hook's PF rule (a model of CAVE_ASM): `emitted` holds the words already in the buffer, oldest first."""
    if (w & PF_UBFX_MASK) != PF_UBFX:
        return w
    rn = (w >> 5) & 31
    for prev in reversed(emitted[-PF_LOOKBACK:]):
        if prev == MRS_NZCV | rn:
            return w + PF_TO_V
        if (prev & 31) == rn:
            return w
    return w


def mark_word(w: int) -> int:
    """What the hook does to one instruction word, apart from the PF rule (a model of CAVE_ASM)."""
    if (w & 0xFFA00C00) == 0x1E200800:
        return w | 0x80000000 if ((w >> 12) & 15) <= 5 else w
    if (w & 0xFFA07C00) == 0x1E204000:
        rd, rn, opc = w & 31, (w >> 5) & 31, (w >> 15) & 63
        if rd == rn and rd < 16 and opc <= 15 and (0xDF38 >> opc) & 1:
            return w | 0x80000000
        return w
    if (w & 0xDF20FC00) == 0x5E20E400:
        rd, rm = w & 31, (w >> 16) & 31
        if rd != rm or rd >= 16:
            return w
        if w & (1 << 29):
            return (w & ~(1 << 29)) | 0x800
        return w if w & (1 << 23) else w | 0x800000
    if (w & 0xDFFFFC00) == 0x4EA1D800:
        return w ^ 0x40400000
    if (w & 0xDFFFFC00) == 0x5EA1D800:
        return w ^ 0x3000
    return w


def branch(src: int, dst: int) -> int:
    off = dst - src
    if off % 4 or not -(1 << 27) <= off < (1 << 27):
        raise PatchError(f"branch from {src:#x} to {dst:#x} out of range")
    return 0x14000000 | ((off >> 2) & 0x3FFFFFF)


@dataclass
class Text:
    slice_off: int  # file offset of the arm64 slice
    vmaddr: int
    fileoff: int  # of __TEXT, relative to the slice
    filesize: int
    text_start: int  # __text section, relative to the slice
    text_end: int
    sections_end: int  # end of the last section in __TEXT, relative to the slice


def arm64_slice(data: bytes) -> tuple[int, int]:
    """(offset, size) of the arm64 Mach-O in a thin or universal file."""
    if len(data) < 32:
        raise PatchError("file too short for Mach-O")
    (be_magic,) = struct.unpack_from(">I", data, 0)
    if be_magic in (FAT_MAGIC, FAT_MAGIC_64):
        (nfat,) = struct.unpack_from(">I", data, 4)
        for i in range(nfat):
            if be_magic == FAT_MAGIC:
                cputype, _sub, off, size, _al = struct.unpack_from(">iiIII", data, 8 + 20 * i)
            else:
                cputype, _sub, off, size, _al, _r = struct.unpack_from(">iiQQII", data, 8 + 32 * i)
            if cputype == CPU_TYPE_ARM64:
                return off, size
        raise PatchError("universal file has no arm64 slice")
    magic, cputype = struct.unpack_from("<Ii", data, 0)
    if magic != MH_MAGIC_64 or cputype != CPU_TYPE_ARM64:
        raise PatchError("not an arm64 Mach-O")
    return 0, len(data)


def parse_text(data: bytes) -> Text:
    base, size = arm64_slice(data)
    magic, cputype, _sub, _ft, ncmds, sizeofcmds = struct.unpack_from("<IiiIII", data, base)
    if magic != MH_MAGIC_64 or cputype != CPU_TYPE_ARM64:
        raise PatchError("arm64 slice is not a 64-bit Mach-O")
    off = base + 32
    end_cmds = off + sizeofcmds
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", data, off)
        if cmdsize < 8 or off + cmdsize > end_cmds:
            raise PatchError("malformed load commands")
        if cmd == LC_SEGMENT_64:
            segname = data[off + 8 : off + 24].rstrip(b"\0")
            vmaddr, _vmsize, fileoff, filesize, _maxp, _initp, nsects, _fl = struct.unpack_from("<QQQQiiII", data, off + 24)
            if segname == b"__TEXT":
                text_start = text_end = None
                sections_end = 0
                for s in range(nsects):
                    so = off + 72 + 80 * s
                    sectname = data[so : so + 16].rstrip(b"\0")
                    _addr, ssize, soff = struct.unpack_from("<QQI", data, so + 32)
                    if soff:
                        sections_end = max(sections_end, soff + ssize)
                    if sectname == b"__text":
                        text_start, text_end = soff, soff + ssize
                if text_start is None:
                    raise PatchError("no __TEXT,__text section")
                if fileoff + filesize > size:
                    raise PatchError("__TEXT extends past the end of the file")
                return Text(base, vmaddr, fileoff, filesize, text_start, text_end, sections_end)
        off += cmdsize
    raise PatchError("no __TEXT segment")


def _word_regex(words: list[int | None]) -> re.Pattern[bytes]:
    parts = []
    for w in words:
        if w is None:  # bl: 0x94000000 | imm26
            parts.append(b"[\\x00-\\xff]{3}[\\x94-\\x97]")
        else:
            parts.append(re.escape(struct.pack("<I", w)))
    return re.compile(b"".join(parts), re.DOTALL)


def find_emitter(data: bytes, t: Text) -> int:
    """Slice-relative offset of the emitter. Matches its body after the first word, which the patch replaces."""
    rx = _word_regex(EMIT_WORD[1:])
    lo, hi = t.slice_off + t.text_start, t.slice_off + t.text_end
    hits = [m.start() - 4 - t.slice_off for m in rx.finditer(data, lo, hi) if (m.start() - lo) % 4 == 0]
    hits = [h for h in hits if h >= t.text_start]
    if len(hits) != 1:
        raise PatchError(f"expected exactly one code emitter, found {len(hits)}: unsupported Rosetta build")
    return hits[0]


def cave_bytes(cave: int, emitter: int, words: list[int | None] = CAVE_WORDS) -> bytes:
    words = list(words)
    words[-1] = branch(cave + 4 * (len(words) - 1), emitter + 4)
    return struct.pack(f"<{len(words)}I", *words)


def plan(data: bytes) -> tuple[str, Text, int, int]:
    """('unpatched' | 'patched' | 'patched-v1' | 'patched-v2', text, emitter, cave), all offsets slice-relative."""
    t = parse_text(data)
    emitter = find_emitter(data, t)
    (first,) = struct.unpack_from("<I", data, t.slice_off + emitter)
    need = 4 * len(CAVE_WORDS)
    if first == EMIT_WORD_FIRST:
        cave = (t.sections_end + 15) & ~15
        if cave + need > t.fileoff + t.filesize:
            raise PatchError(f"no room after the last __TEXT section ({t.fileoff + t.filesize - cave} bytes)")
        if any(data[t.slice_off + cave : t.slice_off + cave + need]):
            raise PatchError(f"the space after the last __TEXT section at {cave:#x} is not empty")
        return "unpatched", t, emitter, cave
    if (first & 0xFC000000) == 0x14000000:
        off = (first & 0x3FFFFFF) << 2
        if off & (1 << 27):
            off -= 1 << 28
        cave = emitter + off
        at = t.slice_off + cave
        if 0 <= cave and at + need <= len(data) and data[at : at + need] == cave_bytes(cave, emitter):
            return "patched", t, emitter, cave
        for name, words in (("patched-v2", CAVE_WORDS_V2), ("patched-v1", CAVE_WORDS_V1)):
            old = cave_bytes(cave, emitter, words)
            if 0 <= cave and data[at : at + len(old)] == old:
                if cave + need > t.fileoff + t.filesize or any(data[at + len(old) : at + need]):
                    raise PatchError("patched by an earlier version of this script, and the new hook does not fit: "
                                     "start again from the .nep-orig file")
                return name, t, emitter, cave
    raise PatchError("the emitter's first instruction is neither the original nor this patch: unknown file")


def patch_bytes(data: bytes) -> tuple[bytes, str, int, int]:
    """Patch (or upgrade an earlier patch); returns (data, state before, emitter, cave)."""
    state, t, emitter, cave = plan(data)
    if state == "patched":
        return data, state, emitter, cave
    out = bytearray(data)
    out[t.slice_off + cave : t.slice_off + cave + 4 * len(CAVE_WORDS)] = cave_bytes(cave, emitter)
    struct.pack_into("<I", out, t.slice_off + emitter, branch(emitter, cave))
    return bytes(out), state, emitter, cave


def write_atomic(path: Path, data: bytes, mode: int) -> None:
    tmp = path.with_name(path.name + ".nep-tmp")
    with open(tmp, "wb") as f:
        f.write(data)
        f.flush()
        os.fsync(f.fileno())
    os.chmod(tmp, mode)
    os.replace(tmp, path)


def sign(path: Path) -> str:
    subprocess.run(["codesign", "-f", "-s", "-", "--preserve-metadata=identifier", str(path)], check=True)
    info = subprocess.run(["codesign", "-dvvv", str(path)], capture_output=True, text=True, check=True)
    for line in (info.stderr + info.stdout).splitlines():
        if line.startswith("CDHash="):
            return line.split("=", 1)[1].strip()
    raise PatchError("codesign printed no CDHash")


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("input", type=Path)
    ap.add_argument("output", type=Path, nargs="?", help="default: patch INPUT in place, keep INPUT.nep-orig")
    ap.add_argument("--check", action="store_true", help="only report whether INPUT is patched (exit 0 if it is)")
    ap.add_argument("--sign", action="store_true", help="ad-hoc sign the result and print its CDHash (macOS)")
    args = ap.parse_args(argv)

    data = args.input.read_bytes()
    try:
        new, state, emitter, cave = patch_bytes(data)
    except PatchError as e:
        print(f"{args.input}: {e}", file=sys.stderr)
        return 1
    print(f"{args.input}: {state} (emitter at {emitter:#x}, hook at {cave:#x})")
    if args.check:
        return 0 if state == "patched" else 2
    out = args.output or args.input
    if state != "patched":
        if args.output is None and state == "unpatched":
            backup = args.input.with_name(args.input.name + ".nep-orig")
            if not backup.exists():
                shutil.copy2(args.input, backup)
                print(f"original kept as {backup}")
        write_atomic(out, new, args.input.stat().st_mode & 0o7777)
        print(f"wrote {out}")
    elif args.output is not None and args.output != args.input:
        write_atomic(out, new, args.input.stat().st_mode & 0o7777)
        print(f"copied to {out}")
    if args.sign:
        if sys.platform != "darwin":
            print("--sign needs macOS codesign", file=sys.stderr)
            return 1
        print(f"CDHash {sign(out)}")
    elif state != "patched":
        print("the old signature is now invalid: run `codesign -f -s - FILE`, then add FILE to the TrustCache")
    return 0


if __name__ == "__main__":
    sys.exit(main())
