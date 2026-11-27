#!/usr/bin/env python3
"""Compile pure-EL1 ravyn_arm64e_el1_shim.c and inject into vma2_arm64.img at 0xfffffe000a864100,
hooking sleh_synchronous ESR_EC == 0 @ 0xfffffe000a0a450c (0% overhead on syscalls/faults/IRQs)."""
import struct, subprocess
from pathlib import Path

SRC  = Path("/mnt/build/ravynOS/arm64/macos27-pi5")
WORK = Path("/mnt/build/ravynOS/arm64/build/macos27-vma2")

VIRT_BASE   = 0xfffffe0007004000
SHIM_VA     = 0xfffffe0008d80000
SHIM_MAX_SZ = 0x3e00  # up to 0xfffffe000a867f00 inside __TEXT_EXEC trailing zeros
HOOK_VA     = 0xfffffe000a0a450c
RET_OK_VA   = 0xfffffe000a0a4c7c
FALL_VA     = 0xfffffe000a0a4534

ld_script = WORK / "el1_shim.ld"
ld_script.write_text(f"""
ENTRY(ravyn_arm64e_el1_shim)
SECTIONS {{
  . = {SHIM_VA:#x};
  .text : {{ *(.text.entry) *(.text*) *(.rodata*) }}
  /DISCARD/ : {{ *(.comment) *(.note*) *(.eh_frame*) }}
}}
""")

subprocess.run([
    "aarch64-linux-gnu-gcc", "-ffreestanding", "-nostdlib", "-O2",
    "-mcpu=cortex-a76", "-mgeneral-regs-only", "-fno-pic", "-fno-stack-protector",
    "-Wl,-T," + str(ld_script),
    str(SRC / "ravyn_arm64e_el1_shim.c"),
    "-o", str(WORK / "ravyn_el1_shim.elf")
], check=True)

# Verify no writable data/bss sections were emitted
sec_out = subprocess.run(["aarch64-linux-gnu-objdump", "-h", str(WORK / "ravyn_el1_shim.elf")],
                         capture_output=True, text=True, check=True).stdout
for line in sec_out.splitlines():
    if any(x in line for x in (".data ", ".bss ")):
        raise RuntimeError("EL1 shim must be pure .text/.rodata (RX-only)! Found: " + line)

subprocess.run([
    "aarch64-linux-gnu-objcopy", "-O", "binary",
    str(WORK / "ravyn_el1_shim.elf"), str(WORK / "ravyn_el1_shim.bin")
], check=True)

shim_bytes = (WORK / "ravyn_el1_shim.bin").read_bytes()
print(f"[EL1-SHIM] Compiled pure-EL1 arm64e shim: {len(shim_bytes)} bytes @ {SHIM_VA:#x}")
assert 0 < len(shim_bytes) <= SHIM_MAX_SZ

# Re-run xlate_vma2_kc.py first or start from vma2_arm64.img
kc = bytearray((WORK / "vma2_arm64.img").read_bytes())

# 1. Inject shim into __TEXT_EXEC trailing space
shim_off = SHIM_VA - VIRT_BASE
kc[shim_off:shim_off + len(shim_bytes)] = shim_bytes

# 2. Patch 5-instruction hook at sleh_synchronous ESR_EC == 0 (0xfffffe000a0a450c):
#    +0x00: mov x0, x19                (0xaa1303e0)
#    +0x04: mov w1, w20                (0x2a1403e1)
#    +0x08: bl  SHIM_VA                (0x94000000 | ((imm26) & 0x3ffffff))
#    +0x0c: cbz w0, RET_OK_VA          (0x34000000 | (((imm19) & 0x7ffff) << 5) | 0)
#    +0x10: b   FALL_VA                (0x14000000 | ((imm26) & 0x3ffffff))
def enc_bl(pc, tgt):
    d = (tgt - pc) >> 2
    assert -(1 << 25) <= d < (1 << 25)
    return 0x94000000 | (d & 0x3ffffff)

def enc_b(pc, tgt):
    d = (tgt - pc) >> 2
    assert -(1 << 25) <= d < (1 << 25)
    return 0x14000000 | (d & 0x3ffffff)

def enc_cbz_w0(pc, tgt):
    d = (tgt - pc) >> 2
    assert -(1 << 18) <= d < (1 << 18)
    return 0x34000000 | ((d & 0x7ffff) << 5) | 0

hook_insns = [
    0xaa1303e0,                        # mov x0, x19
    0x2a1403e1,                        # mov w1, w20
    enc_bl(HOOK_VA + 8, SHIM_VA),      # bl ravyn_arm64e_el1_shim
    enc_cbz_w0(HOOK_VA + 12, RET_OK_VA), # cbz w0, sleh_return_el0
    enc_b(HOOK_VA + 16, FALL_VA),      # b sleh_normal_dispatch
]
hook_off = HOOK_VA - VIRT_BASE
for i, insn in enumerate(hook_insns):
    struct.pack_into("<I", kc, hook_off + i * 4, insn)

# 3. Patch di_root_ramfile_init waitQuiet timeout (-1 -> 1.07s) so IOHDIXController attaches promptly
wq_off = 0xfffffe000a7bd7c0 - VIRT_BASE
assert struct.unpack_from("<I", kc, wq_off)[0] == 0x92800001
struct.pack_into("<I", kc, wq_off, 0xd2a80001)

# 4. Shorten post-mountroot waitQuiet(30s) @ 0xfffffe000a7e811c..24 to 1.07s
wq2 = 0xfffffe000a7e811c - VIRT_BASE
assert struct.unpack_from("<I", kc, wq2)[0] == 0xd2958001
struct.pack_into("<III", kc, wq2, 0xd2a80001, 0xd503201f, 0xd503201f)

# 5. Skip blocking SecureRootName/xART callback (void) & ARV rootvp check for ephemeral RestoreRamDisk
for va_p, exp in [(0xfffffe000a474edc, 0x940d1d9f), (0xfffffe000a475128, 0x35004168)]:
    po = va_p - VIRT_BASE
    assert struct.unpack_from("<I", kc, po)[0] == exp, hex(struct.unpack_from("<I", kc, po)[0])
    struct.pack_into("<I", kc, po, 0xd503201f)

out_path = WORK / "vma2_arm64_e.img"
out_path.write_bytes(kc)
print(f"[EL1-SHIM] Wrote {out_path} ({len(kc)} bytes), hooked @ {HOOK_VA:#x} -> {SHIM_VA:#x}")
