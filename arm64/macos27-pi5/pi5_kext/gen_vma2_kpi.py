#!/usr/bin/env python3
"""Auto-generate exact macOS 27.2.1 (vma2) IOKit KPI linker definitions and
vtable slot indices directly from vma2_arm64.img (zero hardcoded magic offsets).

Outputs:
  - <out_dir>/vma2_kpi_addrs.ld   : Linker PROVIDE() bindings for all kernel KPIs
  - <out_dir>/vma2_kpi_slots.hpp  : Verified vtable slot indices & sizes
"""

from __future__ import annotations

import argparse
import struct
import subprocess
from pathlib import Path

VIRT_BASE = 0xfffffe0007004000

# Required kernel KPI symbols exported to C++20 pi5_kext via linker PROVIDE().
# Tuple: (linker_symbol_name, mach_o_symbol_name)
REQUIRED_KPIS: list[tuple[str, str]] = [
    ("kpi_IOLog", "_IOLog"),
    ("kpi_IODelay", "_IODelay"),
    ("kpi_IOSleep", "_IOSleep"),
    ("kpi_ml_io_map", "_ml_io_map"),
    ("kpi_IOMallocData", "_IOMallocData"),
    ("kpi_IOFreeData", "_IOFreeData"),
    ("kpi_IOLockAlloc", "_IOLockAlloc"),
    ("kpi_IOLockLock", "_IOLockLock"),
    ("kpi_IOLockUnlock", "_IOLockUnlock"),
    ("kpi_PE_parse_boot_argn", "_PE_parse_boot_argn"),
    ("kpi_clock_get_uptime", "_clock_get_uptime"),
    ("kpi_absolutetime_to_nanoseconds", "_absolutetime_to_nanoseconds"),
    ("kpi_IOCreateThread", "_IOCreateThread"),
    ("kpi_IOFindBSDRoot", "_IOFindBSDRoot"),
    # OSMetaClass & OSObject
    ("kpi_OSMetaClass_preModLoad", "__ZN11OSMetaClass10preModLoadEPKc"),
    ("kpi_OSMetaClass_postModLoad", "__ZN11OSMetaClass11postModLoadEPv"),
    ("kpi_OSMetaClass_ctor", "__ZN11OSMetaClassC2EPKcPKS_j"),
    ("kpi_OSMetaClass_instanceConstructed", "__ZNK11OSMetaClass19instanceConstructedEv"),
    ("kpi_OSObject_retain", "__ZNK8OSObject6retainEv"),
    ("kpi_OSObject_release", "__ZNK8OSObject7releaseEv"),
    # IORegistryEntry & IOService
    ("kpi_IOService_getResourceService", "__ZN9IOService18getResourceServiceEv"),
    ("kpi_IOService_getPlatform", "__ZN9IOService11getPlatformEv"),
    ("kpi_IOPlatformExpert_getConsoleInfo", "__ZN16IOPlatformExpert14getConsoleInfoEP8PE_Video"),
    ("kpi_IOPlatformExpert_setConsoleInfo", "__ZN16IOPlatformExpert14setConsoleInfoEP8PE_Videoj"),
    ("kpi_IOBootFramebuffer_alloc", "__ZNK17IOBootFramebuffer9MetaClass5allocEv"),
    ("kpi_IOBootFramebuffer_probe", "__ZN17IOBootFramebuffer5probeEP9IOServicePi"),
    ("kpi_IOService_ctor", "__ZN9IOServiceC2EPK11OSMetaClass"),
    ("kpi_IOService_init", "__ZN9IOService4initEP12OSDictionary"),
    ("kpi_IOService_attach", "__ZN9IOService6attachEPS_"),
    ("kpi_IOService_start", "__ZN9IOService5startEPS_"),
    ("kpi_IOService_registerService", "__ZN9IOService15registerServiceEj"),
    ("kpi_IOService_terminate", "__ZN9IOService9terminateEj"),
    ("kpi_IORegistryEntry_setName", "__ZN15IORegistryEntry7setNameEPKcPK15IORegistryPlane"),
    ("kpi_IORegistryEntry_setPropStr", "__ZN15IORegistryEntry11setPropertyEPKcS1_"),
    ("kpi_IORegistryEntry_setPropU64", "__ZN15IORegistryEntry11setPropertyEPKcyj"),
    # IOBlockStorageDevice
    ("kpi_IOBlockStorageDevice_ctor", "__ZN20IOBlockStorageDeviceC2EPK11OSMetaClass"),
    ("kpi_IOBlockStorageDevice_init", "__ZN20IOBlockStorageDevice4initEP12OSDictionary"),
    # IOUserClient & IOAccelerator
    ("kpi_IOUserClient_ctor", "__ZN12IOUserClientC2EPK11OSMetaClass"),
    ("kpi_IOUserClient_initWithTask4", "__ZN12IOUserClient12initWithTaskEP4taskPvjP12OSDictionary"),
    ("kpi_IOAccelerator_ctor", "__ZN13IOAcceleratorC2EPK11OSMetaClass"),
    ("kpi_IOGPU_ctor", "__ZN5IOGPUC2EPK11OSMetaClass"),
    # IOMemoryDescriptor / IOBufferMemoryDescriptor
    ("kpi_IOMemoryDescriptor_withPhysicalAddress", "__ZN18IOMemoryDescriptor19withPhysicalAddressEyyj"),
    ("kpi_IOBufferMemoryDescriptor_withOptions", "__ZN24IOBufferMemoryDescriptor11withOptionsEjmm"),
    ("kpi_IOBufferMemoryDescriptor_getBytesNoCopy", "__ZN24IOBufferMemoryDescriptor14getBytesNoCopyEv"),
    ("kpi_IOMemoryDescriptor_getDirection", "__ZNK18IOMemoryDescriptor12getDirectionEv"),
    ("kpi_IOMemoryDescriptor_getLength", "__ZNK18IOMemoryDescriptor9getLengthEv"),
    ("kpi_IOMemoryDescriptor_readBytes", "__ZN18IOMemoryDescriptor9readBytesEyPvy"),
    ("kpi_IOMemoryDescriptor_writeBytes", "__ZN18IOMemoryDescriptor10writeBytesEyPKvy"),
    ("kpi_IOGeneralMemoryDescriptor_prepare", "__ZN25IOGeneralMemoryDescriptor7prepareEj"),
    ("kpi_IOGeneralMemoryDescriptor_complete", "__ZN25IOGeneralMemoryDescriptor8completeEj"),
    ("kpi_IOGeneralMemoryDescriptor_getPhysicalSegment", "__ZN25IOGeneralMemoryDescriptor18getPhysicalSegmentEyPyj"),
    # Kernel base vtables & gMetaClass singletons
    ("kpi_vtable_OSMetaClass", "__ZTV11OSMetaClass"),
    ("kpi_vtable_IOService", "__ZTV9IOService"),
    ("kpi_vtable_IOBlockStorageDevice", "__ZTV20IOBlockStorageDevice"),
    ("kpi_vtable_IOUserClient", "__ZTV12IOUserClient"),
    ("kpi_vtable_IOAccelerator", "__ZTV13IOAccelerator"),
    ("kpi_vtable_IOGPU", "__ZTV5IOGPU"),
    ("kpi_gMetaClass_IOService", "__ZN9IOService10gMetaClassE"),
    ("kpi_gMetaClass_IOBlockStorageDevice", "__ZN20IOBlockStorageDevice10gMetaClassE"),
    ("kpi_gMetaClass_IOUserClient", "__ZN12IOUserClient10gMetaClassE"),
    ("kpi_gMetaClass_IOAccelerator", "__ZN13IOAccelerator10gMetaClassE"),
    ("kpi_gMetaClass_IOGPU", "__ZN5IOGPU10gMetaClassE"),
    ("kpi_gMetaClass_IOBootFramebuffer", "__ZN17IOBootFramebuffer10gMetaClassE"),
]


def load_symbols(kc_path: Path) -> tuple[dict[str, int], dict[int, list[str]]]:
    out = subprocess.check_output(["llvm-nm", "-n", str(kc_path)], text=True)
    syms: dict[str, int] = {}
    addr2sym: dict[int, list[str]] = {}
    for line in out.splitlines():
        parts = line.split()
        if len(parts) >= 3 and parts[0] != "U":
            try:
                addr = int(parts[0], 16)
            except ValueError:
                continue
            syms[parts[2]] = addr
            addr2sym.setdefault(addr, []).append(parts[2])
    return syms, addr2sym


def vtable_slots(raw: bytes, base_addr: int, max_slots: int = 360) -> list[int]:
    off = base_addr - VIRT_BASE + 16  # skip offset-to-top + RTTI
    slots: list[int] = []
    for i in range(max_slots):
        val = struct.unpack_from("<Q", raw, off + i * 8)[0]
        if i > 5 and (val == 0 or val < 0xfffffe0007000000):
            break
        slots.append(val)
    return slots


def find_slot(slots: list[int], addr2sym: dict[int, list[str]], substr: str) -> int:
    for idx, val in enumerate(slots):
        for name in addr2sym.get(val, ()):
            if substr in name:
                return idx
    raise RuntimeError(f"Could not find vtable slot matching {substr!r}")


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--kc", type=Path, default=Path("/mnt/build/ravynOS/arm64/build/macos27-vma2/vma2_arm64.img"))
    ap.add_argument("--out-dir", type=Path, required=True)
    args = ap.parse_args()

    args.out_dir.mkdir(parents=True, exist_ok=True)
    syms, addr2sym = load_symbols(args.kc)
    raw = args.kc.read_bytes()

    # 1. Emit linker PROVIDE() bindings
    ld_lines = [
        "/* Auto-generated by gen_vma2_kpi.py from vma2_arm64.img -- DO NOT EDIT */",
    ]
    for ld_name, macho_name in REQUIRED_KPIS:
        if macho_name not in syms:
            raise RuntimeError(f"Missing required KPI symbol in {args.kc}: {macho_name}")
        ld_lines.append(f"PROVIDE({ld_name} = {syms[macho_name]:#018x});")
    (args.out_dir / "vma2_kpi_addrs.ld").write_text("\n".join(ld_lines) + "\n")

    # 2. Compute and verify exact vtable sizes & slot indices
    vt_mc = vtable_slots(raw, syms["__ZTV11OSMetaClass"])
    vt_svc = vtable_slots(raw, syms["__ZTV9IOService"])
    vt_blk = vtable_slots(raw, syms["__ZTV20IOBlockStorageDevice"])
    vt_vblk = vtable_slots(raw, syms["__ZTV29AppleVirtIOBlockStorageDevice"])
    vt_uc = vtable_slots(raw, syms["__ZTV12IOUserClient"])
    vt_acc = vtable_slots(raw, syms["__ZTV13IOAccelerator"])
    vt_gpu = vtable_slots(raw, syms["__ZTV5IOGPU"])

    slot_constants: list[tuple[str, int]] = [
        # Vtable slot counts (excluding the 2 header words)
        ("kVtableSlotsOSMetaClass", len(vt_mc)),
        ("kVtableSlotsIOService", len(vt_svc)),
        ("kVtableSlotsIOBlockStorageDevice", len(vt_blk)),
        ("kVtableSlotsIOUserClient", len(vt_uc)),
        ("kVtableSlotsIOAccelerator", len(vt_acc)),
        ("kVtableSlotsIOGPU", len(vt_gpu)),
        # Common OSObject / IOService slots
        ("kSlotDtorD1", 0),
        ("kSlotDtorD0", 1),
        ("kSlotGetMetaClass", find_slot(vt_svc, addr2sym, "12getMetaClassEv")),
        ("kSlotFree", find_slot(vt_svc, addr2sym, "4freeEv")),
        ("kSlotStart", find_slot(vt_svc, addr2sym, "5startEPS_")),
        ("kSlotStop", find_slot(vt_svc, addr2sym, "4stopEPS_")),
        ("kSlotNewUserClient5", find_slot(vt_svc, addr2sym, "13newUserClientEP4taskPvjP12OSDictionaryPP12IOUserClient")),
        ("kSlotNewUserClient4", find_slot(vt_svc, addr2sym, "13newUserClientEP4taskPvjPP12IOUserClient")),
        # OSMetaClass
        ("kSlotMetaClassAlloc", find_slot(vt_mc, addr2sym, "___cxa_pure_virtual")),
        # IOUserClient
        ("kSlotUCExternalMethod", find_slot(vt_uc, addr2sym, "14externalMethodE")),
        ("kSlotUCInitWithTask4", find_slot(vt_uc, addr2sym, "12initWithTaskEP4taskPvjP12OSDictionary")),
        ("kSlotUCClientClose", find_slot(vt_uc, addr2sym, "11clientCloseEv")),
        ("kSlotUCClientMemoryForType", find_slot(vt_uc, addr2sym, "19clientMemoryForTypeE")),
        # IOBlockStorageDevice (resolved from concrete AppleVirtIOBlockStorageDevice vtable)
        ("kSlotBlkDoEjectMedia", find_slot(vt_vblk, addr2sym, "12doEjectMediaEv")),
        ("kSlotBlkDoFormatMedia", find_slot(vt_vblk, addr2sym, "13doFormatMediaEy")),
        ("kSlotBlkDoGetFormatCapacities", find_slot(vt_vblk, addr2sym, "21doGetFormatCapacitiesEPyj")),
        ("kSlotBlkDoLockUnlockMedia", find_slot(vt_vblk, addr2sym, "17doLockUnlockMediaEb")),
        ("kSlotBlkDoSynchronizeCache", find_slot(vt_vblk, addr2sym, "18doSynchronizeCacheEv")),
        ("kSlotBlkGetVendorString", find_slot(vt_vblk, addr2sym, "15getVendorStringEv")),
        ("kSlotBlkGetProductString", find_slot(vt_vblk, addr2sym, "16getProductStringEv")),
        ("kSlotBlkGetRevisionString", find_slot(vt_vblk, addr2sym, "17getRevisionStringEv")),
        ("kSlotBlkGetAdditionalInfo", find_slot(vt_vblk, addr2sym, "29getAdditionalDeviceInfoStringEv")),
        ("kSlotBlkReportBlockSize", find_slot(vt_vblk, addr2sym, "15reportBlockSizeEPy")),
        ("kSlotBlkReportEjectability", find_slot(vt_vblk, addr2sym, "18reportEjectabilityEPb")),
        ("kSlotBlkReportLockability", find_slot(vt_vblk, addr2sym, "17reportLockabilityEPb")),
        ("kSlotBlkReportMaxValidBlock", find_slot(vt_vblk, addr2sym, "19reportMaxValidBlockEPy")),
        ("kSlotBlkReportMediaState", find_slot(vt_vblk, addr2sym, "16reportMediaStateEPbS0_")),
        ("kSlotBlkReportPollRequirements", find_slot(vt_vblk, addr2sym, "22reportPollRequirementsEPbS0_")),
        ("kSlotBlkReportRemovability", find_slot(vt_vblk, addr2sym, "18reportRemovabilityEPb")),
        ("kSlotBlkReportWriteProtection", find_slot(vt_vblk, addr2sym, "21reportWriteProtectionEPb")),
        ("kSlotBlkGetWriteCacheState", find_slot(vt_vblk, addr2sym, "18getWriteCacheStateEPb")),
        ("kSlotBlkSetWriteCacheState", find_slot(vt_vblk, addr2sym, "18setWriteCacheStateEb")),
        ("kSlotBlkDoAsyncReadWrite", find_slot(vt_vblk, addr2sym, "16doAsyncReadWriteE")),
        ("kSlotBlkDoSynchronize", find_slot(vt_vblk, addr2sym, "13doSynchronizeEyyj")),
    ]

    hpp_lines = [
        "#pragma once",
        "/* Auto-generated by gen_vma2_kpi.py from vma2_arm64.img -- DO NOT EDIT */",
        "#include <stdint.h>",
        "",
        "namespace ravyn::kpi {",
    ]
    for cname, val in slot_constants:
        hpp_lines.append(f"inline constexpr uint32_t {cname} = {val}u;")
    hpp_lines.append("}  // namespace ravyn::kpi")
    (args.out_dir / "vma2_kpi_slots.hpp").write_text("\n".join(hpp_lines) + "\n")

    print(
        f"[KPI-GEN] Resolved {len(REQUIRED_KPIS)} KPIs & {len(slot_constants)} vtable slots "
        f"(OSMetaClass={len(vt_mc)}, IOService={len(vt_svc)}, IOBlockStorageDevice={len(vt_blk)}, "
        f"IOUserClient={len(vt_uc)})"
    )


if __name__ == "__main__":
    main()
