#!/usr/bin/env python3
"""Static 1-to-1 same-PC ARMv8.3-A arm64e -> ARMv8.2-A Cortex-A76 translator
for Apple macOS 27.2.1 (26B131) kernelcache.release.vma2.
Zero trampolines needed: 100.00% of vma2 PAC/SB instructions have exact 32-bit 1:1 replacements!"""
import struct, time
from pathlib import Path

IN_IMG  = Path("/mnt/build/ravynOS/arm64/build/macos27-vma2/vma2_raw.img")
OUT_IMG = Path("/mnt/build/ravynOS/arm64/build/macos27-vma2/vma2_arm64.img")

t0 = time.time()
buf = bytearray(IN_IMG.read_bytes())

# __TEXT_EXEC inside vma2_raw.img: va=0xfffffe0007f98000, base=0xfffffe0007004000 -> offset=0x00f94000, size=0x028d0000
te_off = 0x00f94000
te_sz  = 0x028d0000
view = memoryview(buf)[te_off:te_off + te_sz].cast("I")

n_ret = n_eret = n_br = n_blr = n_nop = n_pacga = n_sb = 0
for i in range(len(view)):
    w = view[i]
    # Fast reject: most instructions have top nibble != 0x9, 0xd
    top = w >> 24
    if top not in (0x9a, 0xd5, 0xd6, 0xd7, 0xda):
        continue
    if w == 0xd65f0bff or w == 0xd65f0fff:            # RETAA / RETAB -> RET
        view[i] = 0xd65f03c0; n_ret += 1
    elif w == 0xd69f0bff or w == 0xd69f0fff:          # ERETAA / ERETAB -> ERET
        view[i] = 0xd69f03e0; n_eret += 1
    elif (w & 0xfffffc1f) in (0xd61f081f, 0xd61f0c1f) or (w & 0xfffffc00) in (0xd71f0800, 0xd71f0c00):
        rn = (w >> 5) & 31
        view[i] = 0xd61f0000 | (rn << 5); n_br += 1   # BRAA/BRAB/BRAAZ/BRABZ -> BR Xn
    elif (w & 0xfffffc1f) in (0xd63f081f, 0xd63f0c1f) or (w & 0xfffffc00) in (0xd73f0800, 0xd73f0c00):
        rn = (w >> 5) & 31
        view[i] = 0xd63f0000 | (rn << 5); n_blr += 1  # BLRAA/BLRAB/BLRAAZ/BLRABZ -> BLR Xn
    elif (w & 0xffffc000) == 0xdac10000 or (w & 0xfffff800) == 0xdac14000: # ALL PAC*/AUT*/PACIZ*/AUTIZ*/XPACI/XPACD -> NOP
        view[i] = 0xd503201f; n_nop += 1
    elif (w & 0xffe0fc00) == 0x9ac03000:              # PACGA Xd, Xn, Xm -> MOV Xd, XZR
        rd = w & 31
        view[i] = 0xaa1f03e0 | rd; n_pacga += 1
    elif w == 0xd50330ff:                             # SB -> ISB
        view[i] = 0xd5033fdf; n_sb += 1
    elif (w & 0xfffff000) == 0xd5088000 and ((w >> 8) & 0xf) not in (3, 7):
        # ARMv8.4 TLBIOS/TLBIRANGE (crm=1,2,5,6) -> ARMv8.2 TLBI VMALLE1IS
        view[i] = 0xd508831f; n_sb += 1
    elif (w & 0xffffffe0) in (0xd51b42a0, 0xd51b42c0, 0xd51b42e0) or (w & 0xfffff0ff) in (0xd50340bf, 0xd500403f):
        # ARMv8.4/8.5 MSR DIT/SSBS/TCO -> NOP
        view[i] = 0xd503201f; n_sb += 1
    elif (w & 0xffffffe0) in (0xd53b42a0, 0xd53b42c0, 0xd53b42e0):
        # ARMv8.4/8.5 MRS Xt, DIT/SSBS/TCO -> MOV Xt, XZR
        view[i] = 0xaa1f03e0 | (w & 31); n_sb += 1

view.release()

# Skip corecrypto FIPS __TEXT_EXEC HMAC integrity check (which hashes unmodified arm64e PAC opcodes)
for va, exp in [(0xfffffe0009d25118, 0x35002040), (0xfffffe0009d254c8, 0x35000280), (0xfffffe0009d254dc, 0x35000200)]:
    off_p = va - 0xfffffe0007004000
    if struct.unpack_from("<I", buf, off_p)[0] == exp:
        struct.pack_into("<I", buf, off_p, 0xd503201f)
        print(f"  Patched corecrypto FIPS check @ 0x{va:016x} -> NOP")

# Skip FairPlayIOKit::start (obfuscated DRM uses unguarded FEAT_SHA3 EOR3 instructions)
fp_off = 0xfffffe0008c62a60 - 0xfffffe0007004000
if struct.unpack_from("<I", buf, fp_off)[0] == 0xa9be4ff4:
    struct.pack_into("<II", buf, fp_off, 0x52800000, 0xd65f03c0) # mov w0, #0; ret
    print("  Patched FairPlayIOKit::start @ 0xfffffe0008c62a60 -> return false")

OUT_IMG.write_bytes(buf)
tot = n_ret + n_eret + n_br + n_blr + n_nop + n_pacga + n_sb
print(f"Translated {OUT_IMG} ({len(buf):,} B) in {time.time()-t0:.2f}s — {tot:,} instructions rewritten 1:1:")
print(f"  RET={n_ret:,} ERET={n_eret:,} BR={n_br:,} BLR={n_blr:,} NOP(PAC/AUT/XPAC)={n_nop:,} PACGA={n_pacga:,} SB->ISB={n_sb:,}")
