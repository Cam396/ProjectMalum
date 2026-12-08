import os
#!/usr/bin/env python3
"""Clean-room Universal (arm64 + arm64e chained-fixups) RavynV3DMetal.bundle builder for macOS 27.2.1 on Pi 5."""
import hashlib
import shutil
import struct
import subprocess
from pathlib import Path

ROOT = Path(os.environ.get("MALUM_WORK_DIR", "build/work"))
SRC_M = ROOT / "pi5-gpu" / "RavynV3DMetal.m"
TBDS = ROOT / "build" / "pi5gpu-tool"
OUT_DIR = Path("/tmp/macos27_metal")
BUNDLE = OUT_DIR / "RavynV3DMetal.bundle"

INFO_PLIST = """<?xml version="1.0" encoding="UTF-8"?>
<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">
<plist version="1.0">
<dict>
    <key>CFBundleDevelopmentRegion</key>
    <string>en</string>
    <key>CFBundleExecutable</key>
    <string>RavynV3DMetal</string>
    <key>CFBundleIdentifier</key>
    <string>com.ravynos.RavynV3DMetal</string>
    <key>CFBundleInfoDictionaryVersion</key>
    <string>6.0</string>
    <key>CFBundleName</key>
    <string>RavynV3DMetal</string>
    <key>CFBundlePackageType</key>
    <string>BNDL</string>
    <key>CFBundleShortVersionString</key>
    <string>2.0</string>
    <key>CFBundleVersion</key>
    <string>27</string>
    <key>NSPrincipalClass</key>
    <string>RavynV3DMTLDevice</string>
</dict>
</plist>
"""

MATH_H = """#pragma once
static inline float fabsf(float x) { return __builtin_fabsf(x); }
static inline float sqrtf(float x) { return __builtin_sqrtf(x); }
static inline float fminf(float a, float b) { return a < b ? a : b; }
static inline float fmaxf(float a, float b) { return a > b ? a : b; }
"""


def build_arm64_chained(src_m: Path, out_bin: Path, inc_dir: Path, res_inc: str) -> None:
    obj = OUT_DIR / "RavynV3DMetal.arm64.o"
    subprocess.run([
        "clang", "-target", "arm64-apple-macos15.0", "-x", "objective-c",
        "-nostdinc", "-I", str(inc_dir), "-isystem", res_inc,
        "-O2", "-fno-stack-protector", "-fno-builtin",
        "-fobjc-runtime=macosx-15.0", "-fno-objc-arc",
        "-c", str(src_m), "-o", str(obj),
    ], check=True)
    subprocess.run([
        "ld64.lld", "-arch", "arm64", "-platform_version", "macos", "15.0", "15.0",
        "-fixup_chains", "-bundle", "-adhoc_codesign",
        str(obj),
        str(TBDS / "libSystem.B.tbd"),
        str(TBDS / "libobjc.A.tbd"),
        str(TBDS / "Foundation.tbd"),
        str(TBDS / "IOKit.tbd"),
        str(TBDS / "IOSurface.tbd"),
        str(TBDS / "Metal.tbd"),
        "-o", str(out_bin),
    ], check=True)


def convert_arm64_to_arm64e_chained(src_arm64: Path, dst_arm64e: Path) -> None:
    """Convert an arm64 DYLD_CHAINED_PTR_64 (fmt=2) bundle into a genuine arm64e
    DYLD_CHAINED_PTR_ARM64E_USERLAND24 (fmt=12) bundle and re-hash all code pages."""
    b = bytearray(src_arm64.read_bytes())

    # 1. Set cpusubtype = CPU_SUBTYPE_ARM64E | CPU_SUBTYPE_PTRAUTH_ABI (0x80000002)
    struct.pack_into("<I", b, 8, 0x80000002)

    # 2. Locate LC_DYLD_CHAINED_FIXUPS and LC_CODE_SIGNATURE
    ncmds = struct.unpack_from("<I", b, 16)[0]
    off = 32
    cf_off = cf_sz = cs_off = cs_sz = 0
    for _ in range(ncmds):
        cmd, cmdsz = struct.unpack_from("<II", b, off)
        if cmd == 0x80000034:  # LC_DYLD_CHAINED_FIXUPS
            cf_off, cf_sz = struct.unpack_from("<II", b, off + 8)
        elif cmd == 0x1D:  # LC_CODE_SIGNATURE
            cs_off, cs_sz = struct.unpack_from("<II", b, off + 8)
        off += cmdsz
    assert cf_off and cf_sz and cs_off and cs_sz

    # 3. Convert every segment pointer_format 2 -> 12 (DYLD_CHAINED_PTR_ARM64E_USERLAND24)
    _ver, starts_off, _imp_off, _sym_off, _imp_cnt, _imp_fmt, _sym_fmt = struct.unpack_from("<7I", b, cf_off)
    scnt = struct.unpack_from("<I", b, cf_off + starts_off)[0]
    total_binds = total_rebases = 0
    for si in range(scnt):
        so = struct.unpack_from("<I", b, cf_off + starts_off + 4 + si * 4)[0]
        if not so:
            continue
        base = cf_off + starts_off + so
        _s_sz, pg_sz, ptr_fmt, seg_off, _max_valid, pg_cnt = struct.unpack_from("<IHHIQH", b, base)
        assert ptr_fmt == 2, f"Expected DYLD_CHAINED_PTR_64 (2), got {ptr_fmt}"
        # Patch pointer_format = 12 (DYLD_CHAINED_PTR_ARM64E_USERLAND24)
        struct.pack_into("<H", b, base + 6, 12)
        for pi in range(pg_cnt):
            po = struct.unpack_from("<H", b, base + 22 + pi * 2)[0]
            if po == 0xFFFF:
                continue
            cur = seg_off + pi * pg_sz + po
            while True:
                assert (cur & 7) == 0, f"Unaligned chained pointer at {cur:#x}"
                val = struct.unpack_from("<Q", b, cur)[0]
                nxt4 = (val >> 51) & 0xFFF
                assert (nxt4 & 1) == 0, f"Odd 4-byte stride {nxt4} at {cur:#x}"
                nxt8 = nxt4 >> 1
                assert nxt8 < 2048, f"nxt8 overflow {nxt8} at {cur:#x}"
                is_bind = (val >> 63) & 1
                if is_bind:
                    ordinal = val & 0xFFFFFF
                    addend = (val >> 24) & 0xFF
                    if addend & 0x80:
                        addend -= 256
                    new_val = (
                        (ordinal & 0xFFFFFF)
                        | ((addend & 0x7FFFF) << 32)
                        | (nxt8 << 51)
                        | (1 << 62)  # bind=1, auth=0
                    )
                    total_binds += 1
                else:
                    target = val & ((1 << 36) - 1)
                    high8 = (val >> 36) & 0xFF
                    new_val = (
                        (target & ((1 << 43) - 1))
                        | (high8 << 43)
                        | (nxt8 << 51)  # bind=0, auth=0
                    )
                    total_rebases += 1
                struct.pack_into("<Q", b, cur, new_val)
                if nxt4 == 0:
                    break
                cur += nxt4 * 4

    # 4. Recompute ALL CodeDirectory page SHA-256 hashes (0..n_code-1)
    sb_magic, _sb_len, sb_cnt = struct.unpack_from(">III", b, cs_off)
    assert sb_magic == 0xFADE0CC0
    resigned = False
    for i in range(sb_cnt):
        _bt, boff = struct.unpack_from(">II", b, cs_off + 12 + i * 8)
        cd = cs_off + boff
        cd_magic, _cd_len, _v, _fl, hash_off, _id_off, _nspec, n_code, code_lim, hsz, htype, _pl, pshift = (
            struct.unpack_from(">IIIIIIIIIBBBB", b, cd)
        )
        if cd_magic == 0xFADE0C02:
            assert htype == 2 and hsz == 32
            pg_sz = 1 << pshift
            for pg in range(n_code):
                start = pg * pg_sz
                end = min(start + pg_sz, code_lim)
                h = hashlib.sha256(bytes(b[start:end])).digest()
                b[cd + hash_off + pg * 32 : cd + hash_off + (pg + 1) * 32] = h
            resigned = True
            break
    assert resigned
    dst_arm64e.write_bytes(b)
    print(f"[METAL] Converted arm64 -> arm64e (USERLAND24): {total_binds} binds, {total_rebases} rebases, {n_code} pages hashed")


def make_universal(arm64_path: Path, arm64e_path: Path, out_path: Path) -> None:
    s1 = arm64_path.read_bytes()
    s2 = arm64e_path.read_bytes()
    align = 16384
    off1 = align
    off2 = (off1 + len(s1) + align - 1) & ~(align - 1)
    hdr = bytearray(off2 + len(s2))
    struct.pack_into(">II", hdr, 0, 0xCAFEBABE, 2)
    struct.pack_into(">IIIII", hdr, 8,  0x0100000C, 0x00000000, off1, len(s1), 14)
    struct.pack_into(">IIIII", hdr, 28, 0x0100000C, 0x80000002, off2, len(s2), 14)
    hdr[off1 : off1 + len(s1)] = s1
    hdr[off2 : off2 + len(s2)] = s2
    out_path.write_bytes(hdr)


def main() -> None:
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    inc_dir = OUT_DIR / "inc"
    inc_dir.mkdir(exist_ok=True)
    (inc_dir / "math.h").write_text(MATH_H)
    res_dir = subprocess.check_output(["clang", "-print-resource-dir"], text=True).strip()
    res_inc = f"{res_dir}/include"

    src = SRC_M.read_text()
    old_guard = "if (prog && strcmp(prog, \"WindowServer\") == 0 && !getenv(\"RAVYN_METAL_WS\")) {"
    new_guard = "if (prog && strcmp(prog, \"WindowServer\") == 0 && getenv(\"RAVYN_NO_METAL_WS\")) {"
    if old_guard in src:
        src = src.replace(old_guard, new_guard, 1)
    patched_m = OUT_DIR / "RavynV3DMetal_m27.m"
    patched_m.write_text(src)

    arm64_bin = OUT_DIR / "RavynV3DMetal.arm64"
    arm64e_bin = OUT_DIR / "RavynV3DMetal.arm64e"
    build_arm64_chained(patched_m, arm64_bin, inc_dir, res_inc)
    convert_arm64_to_arm64e_chained(arm64_bin, arm64e_bin)

    macos_dir = BUNDLE / "Contents" / "MacOS"
    macos_dir.mkdir(parents=True, exist_ok=True)
    (BUNDLE / "Contents" / "Info.plist").write_text(INFO_PLIST)
    univ = macos_dir / "RavynV3DMetal"
    make_universal(arm64_bin, arm64e_bin, univ)
    univ.chmod(0o755)
    print(f"[METAL] Built Universal (arm64 + arm64e USERLAND24) {univ}: {univ.stat().st_size} bytes")


if __name__ == "__main__":
    main()
