#!/usr/bin/env python3
"""Build and inject the clean-room C++20 Raspberry Pi 5 (BCM2712) hardware driver
suite (`pi5_kext`) into macOS 27.2.1 `vma2_arm64_e.img`.

Memory placement inside dead FairPlayIOKit cipher regions (zero live symbol overlap,
zero writes outside FairPlayIOKit; com.apple.filesystems.udf is untouched):
  - RO (.rodata)        : 0xfffffe0008d00000 .. 0xfffffe0008d7f000 (508 KiB max)
  - RX (.text)          : 0xfffffe0008d88000 .. 0xfffffe0008df7000 (444 KiB max)
  - RW (.data + .bss)   : 0xfffffe000ad1e000 .. 0xfffffe000ad24000 ( 24 KiB max)

RO/RX split and per-file optimisation layout adopted from Pectin by Cosmo
(github.com/Cosmo/pectin), used with permission.

Single-instruction hook in bsd_init:
  - 0xfffffe000a474e8c: `bl _IOFindBSDRoot` -> `bl ravyn_pi5_before_find_bsd_root`
"""

from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import struct
import subprocess
from pathlib import Path

VIRT_BASE = 0xfffffe0007004000
KEXT_RO_VA = 0xfffffe0008d00000
KEXT_RO_MAX = 0x7f000
KEXT_RX_VA = 0xfffffe0008d88000
KEXT_RX_MAX = 0x6f000
KEXT_RW_VA = 0xfffffe000ad1e000
KEXT_RW_MAX = 0x6000
HOOK_BL_VA = 0xfffffe000a474e8c
HOOK_EXPECTED_INSN = 0x940d1847  # bl 0xfffffe000a7bafa8 (_IOFindBSDRoot)
BRK_DEAD_INSN = 0xd429a980  # brk #0x4d4c

BTI_C = 0xd503245f
PACIBSP = 0xd503237f
ARM64_NOP = 0xd503201f

# Persistent EAN/xART key store (nvstore_ean.cpp, ported from Pectin):
# Redirect AppleNVMeEAN and AppleVirtualPlatformXART::initialize_key to Malum's handlers.
NVSTORE_REDIRECTS = [
    ("__ZN12AppleNVMeEAN10eanGetSizeEj", "malum_nv_ean_get_size"),
    ("__ZN12AppleNVMeEAN17eanGetUpdateCountEj", "malum_nv_ean_get_update_count"),
    ("__ZN12AppleNVMeEAN7eanReadEjPvj", "malum_nv_ean_read"),
    ("__ZN12AppleNVMeEAN7eanReadEjP18IOMemoryDescriptorj", "malum_nv_ean_read_md"),
    ("__ZN12AppleNVMeEAN8eanWriteEjPvj", "malum_nv_ean_write"),
    ("__ZN12AppleNVMeEAN8eanWriteEjP18IOMemoryDescriptorj", "malum_nv_ean_write_md"),
    ("__ZN12AppleNVMeEAN7eanSwapEjj", "malum_nv_ean_swap"),
    ("__ZN12AppleNVMeEAN8eanEraseEj", "malum_nv_ean_erase"),
    ("__ZN24AppleVirtualPlatformXART14initialize_keyEv", "malum_nv_xart_initialize_key"),
]
NVSTORE_DATA = [
    ("kpi_nv_xart_entropy", "__ZL8_entropy"),
    ("kpi_nv_gMetaClass_AppleNVMeEAN", "__ZN12AppleNVMeEAN10gMetaClassE"),
]
# inject_el1_shim.py previously NOPed three AppleVirtualPlatformXART bl call sites so
# AppleVirtualPlatformXART::initialize_key would not trap without nvstore. Restore them
# idempotently here when nvstore_ean is injected so XART calls malum_nv_xart_initialize_key.
XART_RESTORE_SITES = [
    (0xfffffe0008aae410, 0x97fffc78),
    (0xfffffe0008aae428, 0x97fffcd0),
    (0xfffffe0008aae4c8, 0x97fffd7d),
]

# Software IOAESAccelerator (aes_accel.cpp, ported from Pectin):
# IOCryptoAcceleratorFamily symbols the subclass links against, base vtable slots
# it overrides, AppleS8000AESAccelerator::start seed table, and Malum's UID key.
AES_SYMS = [
    ("kpi_aes_ctor", "__ZN16IOAESAcceleratorC2EPK11OSMetaClass"),
    ("kpi_aes_vtable", "__ZTV16IOAESAccelerator"),
    ("kpi_aes_gMetaClass", "__ZN16IOAESAccelerator10gMetaClassE"),
    ("kpi_aes_start", "__ZN16IOAESAccelerator5startEP9IOService"),
    ("kpi_aes_completeAESQuantum", "__ZN16IOAESAccelerator18completeAESQuantumEP23IOAESAcceleratorCommand"),
]
AES_SLOTS = [
    ("kSlotDtorD1_check", "__ZN16IOAESAcceleratorD1Ev", 0),
    ("kSlotDtorD0_check", "__ZN16IOAESAcceleratorD0Ev", 1),
    ("kSlotGetMetaClass_check", "__ZNK16IOAESAccelerator12getMetaClassEv", 7),
    ("kSlotAesIsKeySupported", "__ZN16IOAESAccelerator14isKeySupportedEj", None),
    ("kSlotAesGetSupportedOptions", "__ZN16IOAESAccelerator19getSupportedOptionsEv", None),
    ("kSlotAesPerformAESQuantum", "__ZN16IOAESAccelerator17performAESQuantumEP23IOAESAcceleratorCommand", None),
    ("kSlotAesPerformImmediateAES", "__ZN16IOAESAccelerator19performImmediateAESEP23IOAESAcceleratorCommand", None),
    ("kSlotAesDisableHardwareKey", "__ZN16IOAESAccelerator18disableHardwareKeyEj", None),
]
AES_LAST_SLOT = "__ZN16IOAESAccelerator12_completeAESEP23IOAESAcceleratorCommand"
AES_S8000_START = "__ZN24AppleS8000AESAccelerator5startEP9IOService"
AES_UID_RE = re.compile(r'uid_key:\s*\n\s*\.ascii\s+"([^"\\]{32})"')

SOURCES = [
    "boot_device.cpp",
    "aes_accel.cpp",
    "nvstore_ean.cpp",
    "vc_mailbox.cpp",
    "cpu_report.cpp",
    "sysinfo_pi5.cpp",
    "status_bcm2712.cpp",
    "led_bcm2712.cpp",
    "rtc_bcm2712.cpp",
    "sdhci_bcm2712.cpp",
    "pcie_bcm2712.cpp",
    "nvme_bcm2712.cpp",
    "nvme_smart_uc.cpp",
    "v3d71_hw.cpp",
    "malum_v3d_service.cpp",
    "display_bcm2712.cpp",
    "iomfb_pi5.cpp",
    "eth_rp1_macb.cpp",
    "usb_storage_rp1.cpp",
    "xhci_rp1.cpp",
    "sdio_bcm2712.cpp",
    "wifi_bcm43455.cpp",
    "bluetooth_cyw43455.cpp",
    "wifi_sdio_bcm2712.cpp",
    "wifi_sdio_dat1.cpp",
    "cyw43455_firmware.cpp",
    "cyw43455_link.cpp",
    "wifi_native_wcl_scan.cpp",
    "wifi_native_scan_worker.cpp",
    "wifi_native_scan_events.cpp",
    "wifi_native_wcl_kernel.cpp",
    "wifi_native_wcl_join.cpp",
    "wifi_native_join_worker.cpp",
    "wifi_native_skywalk.cpp",
    "wifi_native_skywalk_radio.cpp",
    "wifi_native_wpa2.cpp",
    "wifi_native_registry.cpp",
    "wifi_native_boot.cpp",
    "wifi_native.cpp",
    "pwrbtn_bcm2712.cpp",
    "smc_pi5.cpp",
    "hdmi_audio_bcm2712.cpp",
    "hdmi_audio_iokit.cpp",
    "apple_usb.cpp",
    "rp1_bus.cpp",
    "rp1_msi.cpp",
    "serial_pl011.cpp",
    "header_rp1.cpp",
    "osmetaclass_lock.cpp",
    "malum_pi5_entry.cpp",
]

# Per-file optimisation policy (all units also pass -fno-unroll-loops):
# - -O2 for hot-path block I/O, Ethernet, xHCI, SDHCI, and the mailbox.
# - -Oz for cold, init-only, and opt-in modules.
# - -Os for the remaining active drivers (GPU, display, default SDIO/Wi-Fi).
SPEED_OPT_SOURCES: frozenset[str] = frozenset({
    "vc_mailbox.cpp",
    "sdhci_bcm2712.cpp",
    "nvme_bcm2712.cpp",
    "eth_rp1_macb.cpp",
    "usb_storage_rp1.cpp",
    "xhci_rp1.cpp",
    "apple_usb.cpp",
})

COMPACT_OPT_SOURCES: frozenset[str] = frozenset({
    "boot_device.cpp",
    "cpu_report.cpp",
    "sysinfo_pi5.cpp",
    "status_bcm2712.cpp",
    "led_bcm2712.cpp",
    "rtc_bcm2712.cpp",
    "pcie_bcm2712.cpp",
    "nvme_smart_uc.cpp",
    "bluetooth_cyw43455.cpp",
    "wifi_sdio_bcm2712.cpp",
    "wifi_sdio_dat1.cpp",
    "cyw43455_firmware.cpp",
    "cyw43455_link.cpp",
    "wifi_native_wcl_scan.cpp",
    "wifi_native_scan_worker.cpp",
    "wifi_native_scan_events.cpp",
    "wifi_native_wcl_kernel.cpp",
    "wifi_native_wcl_join.cpp",
    "wifi_native_join_worker.cpp",
    "wifi_native_skywalk.cpp",
    "wifi_native_skywalk_radio.cpp",
    "wifi_native_wpa2.cpp",
    "wifi_native_registry.cpp",
    "wifi_native_boot.cpp",
    "wifi_native.cpp",
    "pwrbtn_bcm2712.cpp",
    "smc_pi5.cpp",
    "hdmi_audio_bcm2712.cpp",
    "hdmi_audio_iokit.cpp",
    "rp1_bus.cpp",
    "rp1_msi.cpp",
    "serial_pl011.cpp",
    "header_rp1.cpp",
    "osmetaclass_lock.cpp",
    "malum_pi5_entry.cpp",
})


def opt_flag_for_source(src_name: str) -> str:
    """Return the compiler optimisation flag (-O2, -Oz, or -Os) for a source file."""
    if src_name in SPEED_OPT_SOURCES:
        return "-O2"
    if src_name in COMPACT_OPT_SOURCES:
        return "-Oz"
    return "-Os"


def enc_bl(pc: int, target: int) -> int:
    delta = (target - pc) >> 2
    if not (-(1 << 25) <= delta < (1 << 25)):
        raise ValueError(f"BL target out of range: {pc:#x} -> {target:#x}")
    return 0x94000000 | (delta & 0x3ffffff)


def enc_b(pc: int, target: int) -> int:
    delta = (target - pc) >> 2
    if not (-(1 << 25) <= delta < (1 << 25)):
        raise ValueError(f"B target out of range: {pc:#x} -> {target:#x}")
    return 0x14000000 | (delta & 0x3ffffff)


def validate_region_sizes(
    ro_len: int,
    ro_span: int,
    rx_len: int,
    rx_span: int,
    rw_span: int,
    ro_max: int = KEXT_RO_MAX,
    rx_max: int = KEXT_RX_MAX,
    rw_max: int = KEXT_RW_MAX,
) -> None:
    """Fail if RO, RX, or RW overflows its fixed FairPlayIOKit kernelcache slot."""
    if not (0 <= ro_len <= ro_max and 0 <= ro_span <= ro_max):
        raise ValueError(f"RO overflow: len={ro_len:#x}, span={ro_span:#x} > {ro_max:#x}")
    if not (0 < rx_len <= rx_max and 0 < rx_span <= rx_max):
        raise ValueError(f"RX overflow: len={rx_len:#x}, span={rx_span:#x} > {rx_max:#x}")
    if not (0 <= rw_span <= rw_max):
        raise ValueError(f"RW overflow: span={rw_span:#x} > {rw_max:#x}")


def generate_linker_script(
    kpi_ld_path: Path,
    brk_test_ro: bool = False,
    ro_va: int = KEXT_RO_VA,
    rx_va: int = KEXT_RX_VA,
    rw_va: int = KEXT_RW_VA,
    extra_includes: tuple[Path, ...] | list[Path] = (),
) -> str:
    """Generate the ld.lld linker script placing .rodata in RO (or in RX for --brk-test-ro)."""
    includes = chr(10).join(f"INCLUDE \"{inc}\"" for inc in (kpi_ld_path, *extra_includes))
    if brk_test_ro:
        return f"""
{includes}
ENTRY(ravyn_pi5_before_find_bsd_root)
SECTIONS {{
  . = {ro_va:#x};
  _ro_end = .;

  . = {rx_va:#x};
  .text : ALIGN(16) {{
    *(.text.startup*)
    KEEP(*(.text.malum_hooks))
    *(.text*)
  }}
  .rodata : ALIGN(16) {{
    KEEP(*(.rodata.malum_msi_frame))
    *(.rodata*)
  }}
  _rx_end = .;

  . = {rw_va:#x};
  .data : ALIGN(16) {{
    *(.data*)
  }}
  .bss : ALIGN(16) {{
    *(.bss*)
    *(COMMON)
  }}
  _rw_end = .;

  /DISCARD/ : {{ *(.comment) *(.note*) *(.eh_frame*) *(.ARM*) }}
}}
"""

    return f"""
{includes}
ENTRY(ravyn_pi5_before_find_bsd_root)
SECTIONS {{
  . = {ro_va:#x};
  .rodata : ALIGN(16) {{
    KEEP(*(.rodata.malum_msi_frame))
    *(.rodata*)
  }}
  _ro_end = .;

  . = {rx_va:#x};
  .text : ALIGN(16) {{
    *(.text.startup*)
    KEEP(*(.text.malum_hooks))
    *(.text*)
  }}
  _rx_end = .;

  . = {rw_va:#x};
  .data : ALIGN(16) {{
    *(.data*)
  }}
  .bss : ALIGN(16) {{
    *(.bss*)
    *(COMMON)
  }}
  _rw_end = .;

  /DISCARD/ : {{ *(.comment) *(.note*) *(.eh_frame*) *(.ARM*) }}
}}
"""


def inject_kext_regions(
    kc: bytearray,
    ro_bytes: bytes,
    rx_bytes: bytes,
    rw_bytes: bytes,
    rw_span: int,
    brk_test_ro: bool = False,
    virt_base: int = VIRT_BASE,
    ro_va: int = KEXT_RO_VA,
    ro_max: int = KEXT_RO_MAX,
    rx_va: int = KEXT_RX_VA,
    rx_max: int = KEXT_RX_MAX,
    rw_va: int = KEXT_RW_VA,
    rw_max: int = KEXT_RW_MAX,
) -> None:
    """Write RO, RX, and RW payloads into kc in place without touching any other region."""
    validate_region_sizes(
        ro_len=len(ro_bytes),
        ro_span=len(ro_bytes),
        rx_len=len(rx_bytes),
        rx_span=len(rx_bytes),
        rw_span=rw_span,
        ro_max=ro_max,
        rx_max=rx_max,
        rw_max=rw_max,
    )
    if len(rw_bytes) > rw_span:
        raise ValueError(f"RW init payload ({len(rw_bytes):#x}) exceeds rw_span ({rw_span:#x})")

    ro_off = ro_va - virt_base
    if brk_test_ro:
        brk_fill = struct.pack("<I", BRK_DEAD_INSN) * (ro_max // 4)
        kc[ro_off : ro_off + ro_max] = brk_fill
    elif ro_bytes:
        kc[ro_off : ro_off + len(ro_bytes)] = ro_bytes

    rx_off = rx_va - virt_base
    kc[rx_off : rx_off + len(rx_bytes)] = rx_bytes

    rw_off = rw_va - virt_base
    kc[rw_off : rw_off + rw_span] = b"\x00" * rw_span
    if rw_bytes:
        kc[rw_off : rw_off + len(rw_bytes)] = rw_bytes


def _decode_adrp(insn: int, pc: int) -> int:
    imm = (((insn >> 5) & 0x7FFFF) << 2) | ((insn >> 29) & 3)
    if imm & (1 << 20):
        imm -= 1 << 21
    return (pc & ~0xFFF) + (imm << 12)


def resolve_nvstore_symbols(kc_ref: Path, synthetic: bool) -> dict[str, int]:
    names = [n for n, _ in NVSTORE_REDIRECTS] + [n for _, n in NVSTORE_DATA]
    if synthetic:
        return {n: 0xfffffe0007100000 + i * 0x100 for i, n in enumerate(names)}
    out = subprocess.check_output(["llvm-nm", "-n", str(kc_ref)], text=True)
    found: dict[str, int] = {}
    wanted = set(names)
    for line in out.splitlines():
        parts = line.split()
        if len(parts) >= 3 and parts[2] in wanted and parts[2] not in found:
            try:
                found[parts[2]] = int(parts[0], 16)
            except ValueError:
                pass
    missing = wanted - found.keys()
    if missing:
        raise SystemExit(f"ERROR: nvstore symbols missing from {kc_ref}: {sorted(missing)}")
    return found


def gen_aes_kpi(here: Path, build: Path, kc_ref: Path, synthetic: bool) -> None:
    """Write aes_kpi_addrs.ld and aes_kpi_slots.hpp for aes_accel.cpp."""
    hw_crypt_path = here.parent / "malum-xlate" / "hw_crypt.S"
    m = AES_UID_RE.search(hw_crypt_path.read_text())
    if not m:
        raise SystemExit(
            f"ERROR: AES: UID key (uid_key .ascii, 32 bytes) not found in {hw_crypt_path}"
        )
    uid = m.group(1).encode()
    if synthetic:
        addrs = {k: 0xfffffe0007200000 + i * 0x100 for i, (k, _) in enumerate(AES_SYMS)}
        addrs["kpi_aes_seed_table"] = 0xfffffe0007300000
        slots = {
            "kSlotAesIsKeySupported": 275,
            "kSlotAesGetSupportedOptions": 276,
            "kSlotAesPerformAESQuantum": 277,
            "kSlotAesPerformImmediateAES": 279,
            "kSlotAesDisableHardwareKey": 280,
        }
        nslots, seeds = 285, 13
    else:
        import gen_vma2_kpi

        syms, _ = gen_vma2_kpi.load_symbols(kc_ref)
        raw = kc_ref.read_bytes()
        vb = gen_vma2_kpi.VIRT_BASE
        need = [n for _, n in AES_SYMS] + [n for _, n, _ in AES_SLOTS] + [AES_LAST_SLOT, AES_S8000_START]
        missing = [n for n in need if n not in syms]
        if missing:
            raise SystemExit(f"ERROR: AES symbols missing from {kc_ref}: {missing}")
        addrs = {k: syms[n] for k, n in AES_SYMS}
        vt = gen_vma2_kpi.vtable_slots(raw, syms["__ZTV16IOAESAccelerator"])
        slots = {}
        for const, name, expect in AES_SLOTS:
            idx = [i for i, v in enumerate(vt) if v == syms[name]]
            if len(idx) != 1 or (expect is not None and idx[0] != expect):
                raise SystemExit(f"ERROR: AES vtable: {name} at slots {idx}, expected {expect}")
            if not const.endswith("_check"):
                slots[const] = idx[0]
        last = [i for i, v in enumerate(vt) if v == syms[AES_LAST_SLOT]]
        if len(last) != 1:
            raise SystemExit(f"ERROR: AES vtable: {AES_LAST_SLOT} at slots {last}")
        nslots = last[0] + 1
        # Seed table: AppleS8000AESAccelerator::start does `adrp xN; add xN,xN,#lo; str xN,[x20,#152]`
        # and `movi v0.2s,#count; str d0,[x20,#160]` before calling IOAESAccelerator::start.
        st = syms[AES_S8000_START]
        words = [struct.unpack_from("<I", raw, st - vb + 4 * i)[0] for i in range(0x300)]
        table = seeds = None
        for i, w in enumerate(words):
            if (w & 0xFFFFFFE0) == 0xF9004E80 and i >= 2:  # str xN, [x20, #152]
                rn = w & 0x1F
                add, adrp = words[i - 1], words[i - 2]
                if (
                    (add & 0xFFC003FF) == (0x91000000 | (rn << 5) | rn)
                    and (adrp & 0x9F00001F) == (0x90000000 | rn)
                ):
                    table = _decode_adrp(adrp, st + 4 * (i - 2)) + ((add >> 10) & 0xFFF)
            if w == 0xFD005280 and i >= 1 and (words[i - 1] & 0xFFF8FC1F) == 0x0F000400:
                mv = words[i - 1]
                seeds = (((mv >> 16) & 7) << 5) | ((mv >> 5) & 0x1F)
        if table is None or not seeds:
            raise SystemExit(
                "ERROR: AES: special-key seed table not found in AppleS8000AESAccelerator::start"
            )
        for j in range(seeds):
            h, hw = struct.unpack_from("<II", raw, table - vb + 24 * j)
            if not (0x834 <= h <= 0xBB7 and hw in (0x7D0, 0x3E8, 0x3E9)):
                raise SystemExit(
                    f"ERROR: AES: seed entry {j} looks wrong (handle {h:#x}, hw key {hw:#x})"
                )
        addrs["kpi_aes_seed_table"] = table
        print(
            f"[PI5-KEXT] AES: IOAESAccelerator vtable {nslots} slots, overrides "
            + ", ".join(f"{k}={v}" for k, v in slots.items())
            + f"; {seeds} special-key seeds @ {table:#x}"
        )

    (build / "aes_kpi_addrs.ld").write_text("".join(f"{k} = {v:#x};\n" for k, v in addrs.items()))
    (build / "aes_kpi_slots.hpp").write_text(
        "#pragma once\n"
        "/* Auto-generated by build_malum_kext.py (gen_aes_kpi) -- DO NOT EDIT */\n"
        "#include <stdint.h>\n\n"
        "namespace ravyn::kpi {\n"
        f"inline constexpr uint32_t kVtableSlotsIOAESAccelerator = {nslots}u;\n"
        + "".join(f"inline constexpr uint32_t {k} = {v}u;\n" for k, v in slots.items())
        + f"inline constexpr uint32_t kAesSeedCount = {seeds}u;\n"
        "/* Malum device UID key: matches malum-xlate/hw_crypt.S uid_key. */\n"
        "inline constexpr uint8_t kAesUidKey[32] = {"
        + ", ".join(f"0x{b:02x}" for b in uid)
        + "};\n"
        "}  // namespace ravyn::kpi\n"
    )


def main() -> None:
    here = Path(__file__).resolve().parent
    ap = argparse.ArgumentParser()
    ap.add_argument("--kc-ref", type=Path,
                    default=Path(os.environ.get("MALUM_KC_REF", "build/work/vma2_arm64.img")))
    ap.add_argument("--kc-in", type=Path,
                    default=Path(os.environ.get("MALUM_KC_IN", "build/work/vma2_arm64_e.img")))
    ap.add_argument("--kc-out", type=Path,
                    default=Path(os.environ.get("MALUM_KC_IN", "build/work/vma2_arm64_e.img")))
    ap.add_argument("--build-dir", type=Path,
                    default=Path(os.environ.get("MALUM_BUILD_DIR", "build/malum-kext")))
    ap.add_argument("--compile-only", action="store_true",
                    help="Compile and link ELF without modifying kernelcache")
    ap.add_argument("--synthetic-kpi", action="store_true",
                    help="Use synthetic KPI stubs for CI/host -Werror compile checks without Apple kernelcache")
    ap.add_argument("--apple-usb", action="store_true",
                    help="Hand the RP1 xHCI controllers to Apple's USB stack (docs/APPLE-USB-STACK.md); "
                         "the boot image also needs apple_usb_dt.py")
    ap.add_argument("--brk-test-ro", action="store_true",
                    help="Keep .rodata in RX and fill the FairPlayIOKit RO slot with BRK #0x4d4c "
                         "to prove the RO slot is dead on hardware")
    args = ap.parse_args()

    if args.synthetic_kpi and not args.compile_only:
        raise SystemExit(
            "ERROR: --synthetic-kpi is restricted to --compile-only verification "
            "and cannot patch or emit deployable hardware images."
        )

    unknown_opt = sorted((SPEED_OPT_SOURCES | COMPACT_OPT_SOURCES) - set(SOURCES))
    if unknown_opt:
        raise SystemExit(f"ERROR: optimisation sets contain unknown files: {unknown_opt}")
    overlap_opt = sorted(SPEED_OPT_SOURCES & COMPACT_OPT_SOURCES)
    if overlap_opt:
        raise SystemExit(f"ERROR: sources listed in both -O2 and -Oz sets: {overlap_opt}")

    missing_tools = [t for t in ("clang++", "ld.lld", "llvm-objcopy", "llvm-nm") if shutil.which(t) is None]
    if missing_tools:
        raise SystemExit(
            f"ERROR: missing required toolchain binaries in PATH: {', '.join(missing_tools)}"
        )

    build = args.build_dir
    build.mkdir(parents=True, exist_ok=True)

    # 1. Auto-generate KPI linker scripts and vtable slot headers
    kpi_cmd = ["python3", str(here / "gen_vma2_kpi.py"), "--out-dir", str(build)]
    kpi_cmd += ["--synthetic"] if args.synthetic_kpi else ["--kc", str(args.kc_ref)]
    subprocess.run(kpi_cmd, check=True)

    nv_syms = resolve_nvstore_symbols(args.kc_ref, args.synthetic_kpi)
    (build / "nvstore_kpi_addrs.ld").write_text(
        "".join(f"{ld_sym} = {nv_syms[kc_sym]:#x};\n" for ld_sym, kc_sym in NVSTORE_DATA)
    )
    gen_aes_kpi(here, build, args.kc_ref, args.synthetic_kpi)

# 2. Compile every C++20 translation unit with strict zero-warning flags and per-file opt policy
    objs: list[Path] = []
    cflags = [
        "clang++",
        "--target=aarch64-none-elf",
        "-std=c++20",
        "-ffreestanding",
        "-nostdlib",
        "-fno-unroll-loops",
        "-ffunction-sections",
        "-fdata-sections",
        "-mcpu=cortex-a76",
        "-mgeneral-regs-only",
        # DMA rings and buffers are ml_io_map()ped as Device memory, where misaligned accesses fault;
        # without this, clang merges byte loads (e.g. read_le16 at an odd offset) into ldurh.
        "-mstrict-align",
        "-fno-pic",
        "-fno-pie",
        "-fno-exceptions",
        "-fno-rtti",
        "-fno-stack-protector",
        "-fno-threadsafe-statics",
        "-fno-use-cxa-atexit",
        "-fno-builtin",
        "-Wall",
        "-Wextra",
        "-Werror",
        f"-I{here}",
        f"-I{build}",
    ]
    for src_name in SOURCES:
        obj = build / (Path(src_name).stem + ".o")
        opt = opt_flag_for_source(src_name)
        subprocess.run([*cflags, opt, "-c", str(here / src_name), "-o", str(obj)], check=True)
        objs.append(obj)

    # 3. Link into exact FairPlayIOKit RO (.rodata), RX (.text), and RW (.data + .bss) addresses
    ld_path = build / "pi5_kext.ld"
    ld_path.write_text(
        generate_linker_script(
            build / "vma2_kpi_addrs.ld",
            brk_test_ro=args.brk_test_ro,
            extra_includes=(build / "nvstore_kpi_addrs.ld", build / "aes_kpi_addrs.ld"),
        )
    )

    elf_name = "pi5_kext_SYNTHETIC_DO_NOT_DEPLOY.elf" if args.synthetic_kpi else "pi5_kext.elf"
    elf_path = build / elf_name
    undef_syms = ["ravyn_hv_vmm_present_hook", *[fn for _, fn in NVSTORE_REDIRECTS]]
    undef_args: list[str] = []
    for sym in undef_syms:
        undef_args += ["-u", sym]
    subprocess.run(
        ["ld.lld", "-T", str(ld_path), "--gc-sections", "-z", "max-page-size=16384",
         *undef_args, *[str(o) for o in objs], "-o", str(elf_path)],
        check=True,
    )

    # 4. Extract RO, RX, and RW payloads and verify symbol & size invariants
    ro_bin = build / ("pi5_kext_ro.synthetic.tmp" if args.synthetic_kpi else "pi5_kext_ro.bin")
    rx_bin = build / ("pi5_kext_rx.synthetic.tmp" if args.synthetic_kpi else "pi5_kext_rx.bin")
    rw_bin = build / ("pi5_kext_rw.synthetic.tmp" if args.synthetic_kpi else "pi5_kext_rw.bin")
    if args.brk_test_ro:
        ro_bin.unlink(missing_ok=True)
        subprocess.run(
            ["llvm-objcopy", "-O", "binary", "-j", ".text", "-j", ".rodata", str(elf_path), str(rx_bin)],
            check=True,
        )
    else:
        subprocess.run(
            ["llvm-objcopy", "-O", "binary", "-j", ".rodata", str(elf_path), str(ro_bin)],
            check=True,
        )
        subprocess.run(
            ["llvm-objcopy", "-O", "binary", "-j", ".text", str(elf_path), str(rx_bin)],
            check=True,
        )
    subprocess.run(
        ["llvm-objcopy", "-O", "binary", "-j", ".data", str(elf_path), str(rw_bin)],
        check=True,
    )

    nm_out = subprocess.check_output(["llvm-nm", str(elf_path)], text=True)
    syms: dict[str, int] = {}
    for line in nm_out.splitlines():
        parts = line.split()
        if len(parts) >= 3:
            try:
                syms[parts[2]] = int(parts[0], 16)
            except ValueError:
                pass

    ro_bytes = b"" if args.brk_test_ro else ro_bin.read_bytes()
    rx_bytes = rx_bin.read_bytes()
    rw_bytes = rw_bin.read_bytes()
    if args.synthetic_kpi:
        ro_bin.unlink(missing_ok=True)
        rx_bin.unlink(missing_ok=True)
        rw_bin.unlink(missing_ok=True)

    ro_span = syms["_ro_end"] - KEXT_RO_VA
    rx_span = syms["_rx_end"] - KEXT_RX_VA
    rw_span = syms["_rw_end"] - KEXT_RW_VA
    entry_va = syms["ravyn_pi5_before_find_bsd_root"]
    vmm_hook_va = syms["ravyn_hv_vmm_present_hook"]

    validate_region_sizes(len(ro_bytes), ro_span, len(rx_bytes), rx_span, rw_span)

    ro_free = KEXT_RO_MAX - ro_span
    rx_free = KEXT_RX_MAX - rx_span
    rw_free = KEXT_RW_MAX - rw_span
    mode_tag = " [BRK-TEST-RO]" if args.brk_test_ro else ""
    print(
        f"[PI5-KEXT] Built clean C++20 suite{mode_tag}: "
        f"RX={rx_span}B/{KEXT_RX_MAX}B (+{rx_free}B free) @ {KEXT_RX_VA:#x} | "
        f"RO={ro_span}B/{KEXT_RO_MAX}B (+{ro_free}B free) @ {KEXT_RO_VA:#x} | "
        f"RW(data+bss)={rw_span}B/{KEXT_RW_MAX}B ({len(rw_bytes)}B init, +{rw_free}B free) @ {KEXT_RW_VA:#x} | "
        f"entry={entry_va:#x}"
    )
    if args.compile_only:
        return

    # 5. Inject RO+RX payloads, zero+write RW payload, and patch bsd_init BL -> entry
    kc = bytearray(args.kc_in.read_bytes())
    inject_kext_regions(kc, ro_bytes, rx_bytes, rw_bytes, rw_span, brk_test_ro=args.brk_test_ro)

    hook_off = HOOK_BL_VA - VIRT_BASE
    cur_insn = struct.unpack_from("<I", kc, hook_off)[0]
    new_insn = enc_bl(HOOK_BL_VA, entry_va)
    cur_is_kext_bl = False
    if (cur_insn & 0xfc000000) == 0x94000000:
        imm26 = cur_insn & 0x3ffffff
        if imm26 & (1 << 25):
            imm26 -= (1 << 26)
        cur_target = HOOK_BL_VA + (imm26 << 2)
        cur_is_kext_bl = (KEXT_RX_VA <= cur_target < KEXT_RX_VA + KEXT_RX_MAX)
    if cur_insn not in (HOOK_EXPECTED_INSN, new_insn) and not cur_is_kext_bl:
        raise RuntimeError(f"Unexpected instruction at {HOOK_BL_VA:#x}: {cur_insn:#010x}")
    struct.pack_into("<I", kc, hook_off, new_insn)

    import gen_vma2_kpi

    ref = args.kc_ref.read_bytes()
    kc_syms, _ = gen_vma2_kpi.load_symbols(args.kc_ref)

    # Patch sysctl_hv_vmm_present -> ravyn_hv_vmm_present_hook (no-op unless malum_bt=1)
    vmm_target_va = gen_vma2_kpi.find_sysctl_hv_vmm_present(ref, kc_syms)
    vmm_off = vmm_target_va - VIRT_BASE
    cur_vmm = struct.unpack_from("<I", kc, vmm_off)[0]
    new_vmm = enc_b(vmm_target_va, vmm_hook_va)
    cur_is_kext_b = False
    if (cur_vmm & 0xfc000000) == 0x14000000:
        imm26 = cur_vmm & 0x3ffffff
        if imm26 & (1 << 25):
            imm26 -= (1 << 26)
        cur_target = vmm_target_va + (imm26 << 2)
        cur_is_kext_b = KEXT_RX_VA <= cur_target < KEXT_RX_VA + KEXT_RX_MAX
    if cur_vmm not in (PACIBSP, BTI_C, new_vmm) and not cur_is_kext_b:
        raise RuntimeError(f"Unexpected instruction at sysctl_hv_vmm_present {vmm_target_va:#x}: {cur_vmm:#010x}")
    struct.pack_into("<I", kc, vmm_off, new_vmm)

    # Patch AppleNVMeEAN + AppleVirtualPlatformXART::initialize_key -> nvstore_ean handlers
    for kc_sym, fn_name in NVSTORE_REDIRECTS:
        site_va = nv_syms[kc_sym]
        target_va = syms[fn_name]
        site_off = site_va - VIRT_BASE
        cur_w = struct.unpack_from("<I", kc, site_off)[0]
        new_w = enc_b(site_va, target_va)
        cur_is_nv_b = False
        if (cur_w & 0xfc000000) == 0x14000000:
            imm26 = cur_w & 0x3ffffff
            if imm26 & (1 << 25):
                imm26 -= (1 << 26)
            cur_target = site_va + (imm26 << 2)
            cur_is_nv_b = KEXT_RX_VA <= cur_target < KEXT_RX_VA + KEXT_RX_MAX
        if cur_w not in (PACIBSP, BTI_C, new_w) and not cur_is_nv_b:
            raise RuntimeError(
                f"Unexpected instruction at nvstore redirect {kc_sym} ({site_va:#x}): {cur_w:#010x}"
            )
        struct.pack_into("<I", kc, site_off, new_w)

    # Restore AppleVirtualPlatformXART bl sites if inject_el1_shim.py NOPed them
    for xart_va, orig_bl in XART_RESTORE_SITES:
        xart_off = xart_va - VIRT_BASE
        cur_w = struct.unpack_from("<I", kc, xart_off)[0]
        if cur_w == ARM64_NOP:
            struct.pack_into("<I", kc, xart_off, orig_bl)
        elif cur_w != orig_bl:
            raise RuntimeError(
                f"Unexpected instruction at XART call site {xart_va:#x}: {cur_w:#010x}"
            )

    if args.apple_usb:
        import apple_usb_patches
        set_spec = gen_vma2_kpi.find_iodmacommand_set_specification(ref, kc_syms)
        for line in apple_usb_patches.apply(kc, ref, kc_syms, set_spec, syms,
                                            KEXT_RX_VA, KEXT_RX_VA + KEXT_RX_MAX):
            print(f"[PI5-KEXT] apple-usb {line}")
        layout = {"msi_frame_va": hex(syms["ravyn_apple_usb_msi_frame"])}
        (build / "apple_usb.json").write_text(json.dumps(layout, indent=2) + "\n")
        print(f"[PI5-KEXT] apple-usb MSI frame @ {layout['msi_frame_va']} -> {build / 'apple_usb.json'}")

    args.kc_out.write_bytes(kc)
    print(
        f"[PI5-KEXT] Injected into {args.kc_out} | hook {HOOK_BL_VA:#x} -> {entry_va:#x} | "
        f"vmm_hook {vmm_target_va:#x} -> {vmm_hook_va:#x} | nvstore_redirects={len(NVSTORE_REDIRECTS)}"
    )


if __name__ == "__main__":
    main()
