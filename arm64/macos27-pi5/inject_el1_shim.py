#!/usr/bin/env python3
"""Compile pure-EL1 ravyn_arm64e_el1_shim.c (EL0 arm64e (e) shim + universal GICv2/GICv3 helpers)
and inject into vma2_arm64.img inside FairPlayIOKit's unused permanent-RX body @ 0xfffffe0008d80000."""
import struct, subprocess
from pathlib import Path

SRC  = Path("/mnt/build/ravynOS/arm64/macos27-pi5")
WORK = Path("/mnt/build/ravynOS/arm64/build/macos27-vma2")

VIRT_BASE   = 0xfffffe0007004000
SHIM_VA     = 0xfffffe0008d80000
SHIM_MAX_SZ = 0x8000  # 32 KiB inside FairPlayIOKit dead cipher body (0x8d80000..0x8df7000)
HOOK_VA     = 0xfffffe000a0a450c
RET_OK_VA   = 0xfffffe000a0a4c7c
FALL_VA     = 0xfffffe000a0a4534

ld_script = WORK / "el1_shim.ld"
ld_script.write_text(f"""
ENTRY(ravyn_arm64e_el1_shim)
SECTIONS {{
  . = {SHIM_VA:#x};
  .text : {{ *(.text.entry) *(.text.gicv2) *(.text*) *(.rodata*) }}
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

# Resolve symbol addresses from ELF
syms = {}
nm_out = subprocess.run(["aarch64-linux-gnu-nm", str(WORK / "ravyn_el1_shim.elf")],
                        capture_output=True, text=True, check=True).stdout
for line in nm_out.splitlines():
    parts = line.split()
    if len(parts) >= 3:
        syms[parts[2]] = int(parts[0], 16)

subprocess.run([
    "aarch64-linux-gnu-objcopy", "-O", "binary",
    str(WORK / "ravyn_el1_shim.elf"), str(WORK / "ravyn_el1_shim.bin")
], check=True)

shim_bytes = (WORK / "ravyn_el1_shim.bin").read_bytes()
print(f"[EL1-SHIM] Compiled pure-EL1 arm64e+GICv2 shim: {len(shim_bytes)} bytes @ {SHIM_VA:#x}")
assert 0 < len(shim_bytes) <= SHIM_MAX_SZ

kc = bytearray((WORK / "vma2_arm64.img").read_bytes())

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

def enc_cbnz_w0(pc, tgt):
    d = (tgt - pc) >> 2
    assert -(1 << 18) <= d < (1 << 18)
    return 0x35000000 | ((d & 0x7ffff) << 5) | 0

# 1. Inject compiled C shim at SHIM_VA
shim_off = SHIM_VA - VIRT_BASE
kc[shim_off:shim_off + len(shim_bytes)] = shim_bytes

# 2. Hook sleh_synchronous ESR_EC == 0 @ 0xfffffe000a0a450c
hook_insns = [
    0xaa1303e0,                                      # mov x0, x19
    0x2a1403e1,                                      # mov w1, w20
    enc_bl(HOOK_VA + 8, syms["ravyn_arm64e_el1_shim"]),
    enc_cbz_w0(HOOK_VA + 12, RET_OK_VA),             # cbz w0, sleh_return_el0
    enc_b(HOOK_VA + 16, FALL_VA),                    # b sleh_normal_dispatch
]
for i, insn in enumerate(hook_insns):
    struct.pack_into("<I", kc, (HOOK_VA - VIRT_BASE) + i * 4, insn)

# 3. Universal GICv2/GICv3 trampolines right after the C shim
tramp_va = (SHIM_VA + len(shim_bytes) + 63) & ~63

# 3a. pe_fiq_init @ 0xfffffe000a7f7b24 (`mrs x8, mpidr_el1` = 0xd53800a8)
pe_va = 0xfffffe000a7f7b24
assert struct.unpack_from("<I", kc, pe_va - VIRT_BASE)[0] == 0xd53800a8
pe_tramp = tramp_va
pe_code = [
    enc_bl(pe_tramp + 0, syms["ravyn_gicv2_pe_fiq_init"]),
    enc_cbz_w0(pe_tramp + 4, pe_tramp + 12),         # if GICv3 (0), skip next insn
    enc_b(pe_tramp + 8, 0xfffffe000a7f7c88),          # if GICv2 -> jump to pe_fiq_init epilogue!
    0xd53800a8,                                      # mrs x8, mpidr_el1 (GICv3 original insn)
    enc_b(pe_tramp + 16, pe_va + 4),                 # back to pe_fiq_init GICv3 path
]
for i, insn in enumerate(pe_code):
    struct.pack_into("<I", kc, (pe_tramp - VIRT_BASE) + i * 4, insn)
struct.pack_into("<I", kc, pe_va - VIRT_BASE, enc_b(pe_va, pe_tramp))
tramp_va += 32

# 3b. sleh_fiq read IAR0 @ 0xfffffe000a0a81b0 (`mrs x20, icc_iar0_el1` = 0xd538c814)
iar_va = 0xfffffe000a0a81b0
assert struct.unpack_from("<I", kc, iar_va - VIRT_BASE)[0] == 0xd538c814
iar_tramp = tramp_va
iar_code = [
    0xf81f0ffe,                                      # str x30, [sp, #-16]!
    enc_bl(iar_tramp + 4, syms["ravyn_gic_read_iar0"]),
    0xaa0003f4,                                      # mov x20, x0
    0xf84107fe,                                      # ldr x30, [sp], #16
    0xd65f03c0,                                      # ret
]
for i, insn in enumerate(iar_code):
    struct.pack_into("<I", kc, (iar_tramp - VIRT_BASE) + i * 4, insn)
struct.pack_into("<I", kc, iar_va - VIRT_BASE, enc_bl(iar_va, iar_tramp))
tramp_va += 32

# 3c. sleh_fiq write EOIR0 @ 0xfffffe000a0a81d0 (`msr icc_eoir0_el1, x20` = 0xd518c834)
eoir_va = 0xfffffe000a0a81d0
assert struct.unpack_from("<I", kc, eoir_va - VIRT_BASE)[0] == 0xd518c834
eoir_tramp = tramp_va
eoir_code = [
    0xf81f0ffe,                                      # str x30, [sp, #-16]!
    0xaa1403e0,                                      # mov x0, x20
    enc_bl(eoir_tramp + 8, syms["ravyn_gic_write_eoir0"]),
    0xf84107fe,                                      # ldr x30, [sp], #16
    0xd65f03c0,                                      # ret
]
for i, insn in enumerate(eoir_code):
    struct.pack_into("<I", kc, (eoir_tramp - VIRT_BASE) + i * 4, insn)
struct.pack_into("<I", kc, eoir_va - VIRT_BASE, enc_bl(eoir_va, eoir_tramp))

# 3d. Fix AppleARMGICv2::initDistributor (0x7fb06c8) & initCPU (0x7fb072c) missing gicd_base + bug!
struct.pack_into("<I", kc, 0xfffffe0007fb06cc - VIRT_BASE, enc_b(0xfffffe0007fb06cc, syms["ravyn_gicv2_init_dist"]))
struct.pack_into("<I", kc, 0xfffffe0007fb0730 - VIRT_BASE, enc_b(0xfffffe0007fb0730, syms["ravyn_gicv2_init_cpu"]))
# 3e. Hook sleh_irq (0xfffffe000a0a7e38) for GICv2 PPI 27 timer + early IRQ dispatch
tramp_va += 32
irq_va = 0xfffffe000a0a7e38
assert struct.unpack_from("<I", kc, irq_va - VIRT_BASE)[0] == 0xd0005ea8
irq_tramp = tramp_va
irq_code = [
    enc_bl(irq_tramp + 0, syms["ravyn_gicv2_sleh_irq_hook"]),
    0xb4000040,                                      # cbz x0, +8 -> skip handleInterrupt
    enc_b(irq_tramp + 8, 0xfffffe000a0a7e40),        # normal handleInterrupt (x0 = ic)
    enc_b(irq_tramp + 12, 0xfffffe000a0a7e64),       # already handled PPI 27 / early IRQ
]
for i, insn in enumerate(irq_code):
    struct.pack_into("<I", kc, (irq_tramp - VIRT_BASE) + i * 4, insn)
struct.pack_into("<I", kc, irq_va - VIRT_BASE, enc_b(irq_va, irq_tramp))
# 3f. Allow Deferred IPIs on AppleARMGICv2 (0xfffffe0007fb0574: cbnz w2, panic -> NOP = immediate SGI #1)
assert struct.unpack_from("<I", kc, 0xfffffe0007fb0574 - VIRT_BASE)[0] == 0x35000242
struct.pack_into("<I", kc, 0xfffffe0007fb0574 - VIRT_BASE, 0xd503201f)
# 3g. Allow cancelDeferredIPI on AppleARMGICv2 (0xfffffe0007fb1408 -> ret)
struct.pack_into("<I", kc, 0xfffffe0007fb1408 - VIRT_BASE, 0xd65f03c0)
# 3h. Standard ARM GICv2m compatibility in AppleVirtualPlatformPCIEMSIController (0xfffffe0008aaca64):
#     Apple vmapple1 checks custom bit 31 (kTypeRegisterValidMask) on MSI_TYPER (+0x08);
#     standard ARM GICv2m (QEMU v2m@8020000) keeps bit 31 = 0 with identical [28:16]=base, [12:0]=count!
assert struct.unpack_from("<I", kc, 0xfffffe0008aaca64 - VIRT_BASE)[0] == 0x36f80468
struct.pack_into("<I", kc, 0xfffffe0008aaca64 - VIRT_BASE, 0xd503201f)
# 3i. Bypass IOPCIDevice::extendedFindPCICapability ascending-only capability cache
#     (QEMU virtio-pci chains Vendor-Specific 0x9 caps descending: 0xc4->0xb4->0xa4...,
#      causing an infinite 0xc4<->0xb4 livelock between cache lookup and IOPCIBridge).
#     Always walk the true PCI capability linked list via IOPCIBridge::extendedFindPCICapability.
assert struct.unpack_from("<I", kc, 0xfffffe000952d1b8 - VIRT_BASE)[0] == 0xb40002c9
struct.pack_into("<I", kc, 0xfffffe000952d1b8 - VIRT_BASE, 0x14000016)
# 3j. Disable SIP/ARV cleanly (CSR_ALLOW_ALL = 0x1fff) & allow mounting sealed APFS roots without iBoot ARV blob
#     - g_csr_active_config (0xfffffe000794a3f8) = 0x1fff (CSR_ALLOW_UNAUTHENTICATED_ROOT | UNTRUSTED_KEXTS | ...)
#     - _is_root_hash_authentication_required (0xfffffe0009bcc3ec): return 0 (keep bti c at +0)
#     - _apfs_vfsop_mount (0xfffffe0009bd431c): skip mandatory sealed root snapshot lookup (NOP)
struct.pack_into("<I", kc, 0xfffffe000794a3f8 - VIRT_BASE, 0x1fff)
assert struct.unpack_from("<I", kc, 0xfffffe0009bcc3ec - VIRT_BASE)[0] == 0xd503237f
struct.pack_into("<II", kc, 0xfffffe0009bcc3ec - VIRT_BASE, 0x52800000, 0xd65f03c0)
assert struct.unpack_from("<I", kc, 0xfffffe0009bd431c - VIRT_BASE)[0] == 0x360016c0
struct.pack_into("<I", kc, 0xfffffe0009bd431c - VIRT_BASE, 0xd503201f)
# 3k. Prevent __darwin_trap_ignition_get_blob (sysctl security.mac.img4.ignition_blob) from
#     sleeping forever waiting for Apple AVP/SEP ignition blob delivery -> return ENOENT (2)
#     so libignition logs "no ignition blob" and proceeds cleanly to launchd!
assert struct.unpack_from("<I", kc, 0xfffffe000844c74c - VIRT_BASE)[0] == 0xd503237f
struct.pack_into("<II", kc, 0xfffffe000844c74c - VIRT_BASE, 0x52800040, 0xd65f03c0)
# 3l. Accept Pure-EL1 (e)-rewritten shared executable pages in cs_validate_page (0xfffffe000a52fe20):
#     PID 1 validates /usr/lib/dyld and shared-cache pages on first fault, then our EL1 (e) shim
#     rewrites arm64e instructions in-place to ARMv8.2-A; when PID 2+ maps the same shared page,
#     cs_validate_page re-hashes it and would otherwise mark *tainted |= 1 -> EBADMACHO (errno 85).
#     Patch cbz w0, 0xfffffe000a52fe98 (0x340003c0) -> b 0xfffffe000a52fe98 (0x1400001e).
assert struct.unpack_from("<I", kc, 0xfffffe000a52fe20 - VIRT_BASE)[0] == 0x340003c0
struct.pack_into("<I", kc, 0xfffffe000a52fe20 - VIRT_BASE, 0x1400001e)

# 4. Shorten di_root_ramfile_init waitQuiet(-1 -> 1.07s) & post-mountroot waitQuiet(30s -> 1.07s)
wq_off = 0xfffffe000a7bd7c0 - VIRT_BASE
assert struct.unpack_from("<I", kc, wq_off)[0] == 0x92800001
struct.pack_into("<I", kc, wq_off, 0xd2a80001)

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
print(f"[EL1-SHIM] Wrote {out_path} ({len(kc)} bytes) | EL0-(e) @ {SHIM_VA:#x} | GICv2/v3 universal!")
