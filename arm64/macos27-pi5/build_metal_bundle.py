#!/usr/bin/env python3
"""Clean-room Universal (arm64 + arm64e) RavynV3DMetal.bundle builder for macOS 27.2.1 on Pi 5."""
import shutil
import subprocess
from pathlib import Path

ROOT = Path("/mnt/build/ravynOS/arm64")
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


def build_slice(arch: str, src_m: Path, out_bin: Path, inc_dir: Path, res_inc: str) -> None:
    obj = OUT_DIR / f"RavynV3DMetal.{arch}.o"
    target = f"{arch}-apple-macos15.0"
    extra = []
    if arch == "arm64e":
        extra = [
            "-fno-ptrauth-calls", "-fno-ptrauth-returns", "-fno-ptrauth-intrinsics",
            "-fno-ptrauth-objc-isa", "-fno-ptrauth-objc-interface-sel", "-fno-ptrauth-objc-class-ro",
        ]
    subprocess.run([
        "clang", "-target", target, "-x", "objective-c",
        "-nostdinc", "-I", str(inc_dir), "-isystem", res_inc,
        "-O2", "-fno-stack-protector", "-fno-builtin",
        *extra,
        "-fobjc-runtime=macosx-15.0", "-fno-objc-arc",
        "-c", str(src_m), "-o", str(obj),
    ], check=True)
    subprocess.run([
        "ld64.lld", "-arch", arch, "-platform_version", "macos", "15.0", "15.0",
        "-bundle", "-adhoc_codesign",
        str(obj),
        str(TBDS / "libSystem.B.tbd"),
        str(TBDS / "libobjc.A.tbd"),
        str(TBDS / "Foundation.tbd"),
        str(TBDS / "IOKit.tbd"),
        str(TBDS / "IOSurface.tbd"),
        str(TBDS / "Metal.tbd"),
        "-o", str(out_bin),
    ], check=True)


def set_arm64e_and_resign_page0(bin_path: Path) -> None:
    """Set Mach-O cpusubtype to CPU_SUBTYPE_ARM64E|PTRAUTH (0x80000002) and update CodeDirectory page-0 SHA-256."""
    import hashlib, struct
    b = bytearray(bin_path.read_bytes())
    struct.pack_into("<I", b, 8, 0x80000002)
    ncmds = struct.unpack_from("<I", b, 16)[0]
    off = 32
    cs_off = cs_sz = 0
    for _ in range(ncmds):
        cmd, cmdsz = struct.unpack_from("<II", b, off)
        if cmd == 0x1D:
            cs_off, cs_sz = struct.unpack_from("<II", b, off + 8)
            break
        off += cmdsz
    assert cs_off and cs_sz
    sb_magic, sb_len, sb_cnt = struct.unpack_from(">III", b, cs_off)
    assert sb_magic == 0xFADE0CC0
    for i in range(sb_cnt):
        _bt, boff = struct.unpack_from(">II", b, cs_off + 12 + i * 8)
        cd = cs_off + boff
        cd_magic, cd_len, _ver, _flags, hash_off, _ident_off, _n_spec, _n_code, _code_lim, hash_sz, hash_type, _plat, page_shift = struct.unpack_from(">IIIIIIIIIBBBB", b, cd)
        if cd_magic == 0xFADE0C02:
            assert hash_type == 2 and hash_sz == 32
            pg_sz = 1 << page_shift
            p0_hash = hashlib.sha256(bytes(b[:pg_sz])).digest()
            b[cd + hash_off : cd + hash_off + 32] = p0_hash
            bin_path.write_bytes(b)
            return
    raise RuntimeError("No CodeDirectory found")


def main() -> None:
    OUT_DIR.mkdir(parents=True, exist_ok=True)
    inc_dir = OUT_DIR / "inc"
    inc_dir.mkdir(exist_ok=True)
    (inc_dir / "math.h").write_text(MATH_H)
    res_dir = subprocess.check_output(["clang", "-print-resource-dir"], text=True).strip()
    res_inc = f"{res_dir}/include"

    src = SRC_M.read_text()
    old_guard = 'if (prog && strcmp(prog, "WindowServer") == 0 && !getenv("RAVYN_METAL_WS")) {'
    new_guard = 'if (prog && strcmp(prog, "WindowServer") == 0 && getenv("RAVYN_NO_METAL_WS")) {'
    if old_guard in src:
        src = src.replace(old_guard, new_guard, 1)
    patched_m = OUT_DIR / "RavynV3DMetal_m27.m"
    patched_m.write_text(src)

    arm64_bin = OUT_DIR / "RavynV3DMetal.arm64"
    arm64e_bin = OUT_DIR / "RavynV3DMetal.arm64e"
    build_slice("arm64", patched_m, arm64_bin, inc_dir, res_inc)
    build_slice("arm64e", patched_m, arm64e_bin, inc_dir, res_inc)
    set_arm64e_and_resign_page0(arm64e_bin)

    if BUNDLE.exists():
        shutil.rmtree(BUNDLE)
    macos_dir = BUNDLE / "Contents" / "MacOS"
    macos_dir.mkdir(parents=True)
    (BUNDLE / "Contents" / "Info.plist").write_text(INFO_PLIST)
    fat_bin = macos_dir / "RavynV3DMetal"
    subprocess.run(["llvm-lipo", "-create", str(arm64_bin), str(arm64e_bin), "-output", str(fat_bin)], check=True)
    print(f"[METAL] Built Universal arm64+arm64e {fat_bin} ({fat_bin.stat().st_size:,} B)")


if __name__ == "__main__":
    main()
