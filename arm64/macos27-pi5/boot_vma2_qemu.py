#!/usr/bin/env python3
"""Build vma2_el2.bin, patch DeviceTree.vma2macosap + boot_args for QEMU virt (-cpu cortex-a76),
and boot REAL Apple macOS 27.2.1 (26B131) kernelcache.release.vma2 + Restore RAMDisk (rd=md0)!"""
import argparse, os, struct, subprocess, sys
from pathlib import Path

sys.path.insert(0, "/mnt/build/Snapintosh-latest/probes")
from appledt import DeviceTree
from nvram import NVRAMBootSpec, empty_bank

ap = argparse.ArgumentParser()
ap.add_argument("--gicv2", action="store_true", help="Test native ARM,gicv2 (Pi 5 GIC-400 mode)")
ARGS = ap.parse_args()

SRC  = Path("/mnt/build/ravynOS/arm64/macos27-pi5")
WORK = Path("/mnt/build/ravynOS/arm64/build/macos27-vma2")
DT_IN = Path("/mnt/build/ravynOS/arm64/downloads/macos27-27.2.1-26B131/DeviceTree.vma2macosap.bin")
RD_IMG = WORK / "ramdisk_gpt.raw"
TC_IMG = WORK / "ramdisk.trustcache.ext"
KC_IMG = WORK / "vma2_arm64_e.img"

# 1. Compile & link vma2_el2.bin at 0x40080000
ld_script = WORK / "el2.ld"
ld_script.write_text("""
ENTRY(_start)
SECTIONS {
  . = 0x40080000;
  .text : { *(.text.boot) *(.text*) }
  .rodata : { *(.rodata*) }
  .data : { *(.data*) }
  .bss : { *(.bss*) *(COMMON) }
}
""")
subprocess.run([
    "aarch64-linux-gnu-gcc", "-ffreestanding", "-nostdlib", "-O2", "-mcpu=cortex-a76",
    "-Wl,-T," + str(ld_script),
    str(SRC / "vma2_el2.S"), str(SRC / "vma2_el2.c"),
    "-o", str(WORK / "vma2_el2.elf")
], check=True)
subprocess.run([
    "aarch64-linux-gnu-objcopy", "-O", "binary",
    str(WORK / "vma2_el2.elf"), str(WORK / "vma2_el2.bin")
], check=True)
print(f"[BUILD] vma2_el2.bin: {(WORK / 'vma2_el2.bin').stat().st_size} bytes")

# 2. Patch DeviceTree.vma2macosap.bin for QEMU virt (4x Cortex-A76, GICv3, PL011 @ 0x09000000)
dt = DeviceTree(DT_IN.read_bytes())
dt.resolve_placeholders()

PHYS_BASE = 0x42FE4000  # 128 KiB before KC for TrustCache; matches VIRT_BASE & 0x1ffffff!
MEM_SIZE  = 0xBC000000  # ~2.93 GiB
VIRT_BASE = 0xfffffe0006FE4000
DT_PA     = 0x48200000
BA_PA     = 0x48280000
TC_PA     = 0x42FE4000
TC_SZ     = TC_IMG.stat().st_size
RD_PA     = 0x48400000
RD_SZ     = RD_IMG.stat().st_size
TOP_KD    = ((RD_PA + RD_SZ) + 0x3fffff) & ~0x3fffff  # 4 MiB aligned above RAMDisk

QEMU_FREQ = 62500000
dt.set_u32("/device-tree", "clock-frequency", QEMU_FREQ)
dt.set("/device-tree", "platform-name", b"vma2macos\x00")
dt.put_u64("/device-tree/chosen", "dram-base", PHYS_BASE)
dt.put_u64("/device-tree/chosen", "dram-size", MEM_SIZE)
dt.put("/device-tree/chosen", "random-seed", os.urandom(256))
dt.put("/device-tree/chosen", "protected-data-access", bytes(4))
dt.put("/device-tree/chosen", "sepfw-load-at-boot", bytes(4))
nv_spec = NVRAMBootSpec(format="chrp-v2", bank_size=0x4000, bank_count=1, common_end=0x2000)
dt.put("/device-tree/chosen", "nvram-proxy-data", empty_bank(nv_spec))
dt.put("/device-tree/chosen", "nvram-bank-size", struct.pack("<I", 0x4000))
dt.put("/device-tree/chosen", "nvram-bank-count", struct.pack("<I", 1))
dt.put("/device-tree/chosen", "nvram-current-bank", struct.pack("<I", 0))
dt.put("/device-tree/chosen", "nvram-total-size", struct.pack("<I", 0x4000))
dt.set("/device-tree/memory", "reg", struct.pack("<QQ", PHYS_BASE, MEM_SIZE))

# Attach RAMDisk + TrustCache in /chosen/memory-map
# IOKit APFS RAMDisk path (di_root_ramfile -> AppleDiskImageDevice -> APFS volume mount!)
dt.put("/device-tree/chosen", "boot-ramdmg-size", struct.pack("<Q", RD_SZ))
dt.put("/device-tree/chosen", "boot-ramdmg-extents", struct.pack("<QQ", RD_PA, RD_SZ))
BOOT_UUID = b"D10C5F4D-49C2-499F-96A2-16C7463AC473" + bytes(1)
# dt.put("/device-tree/chosen", "boot-uuid", BOOT_UUID)
dt.put("/device-tree/chosen", "apfs-preboot-uuid", BOOT_UUID)
dt.put("/device-tree/chosen/memory-map", "TrustCache", struct.pack("<QQ", TC_PA, TC_SZ))

# Trim CPUs to 4 cores (matching Pi 5!)
for i in range(4, 32):
    p_cpu = f"/device-tree/cpus/cpu{i}"
    if p_cpu in dt.nodes:
        del dt.nodes[p_cpu]
        if p_cpu in dt.children.get("/device-tree/cpus", []):
            dt.children["/device-tree/cpus"].remove(p_cpu)
for i in range(4):
    p_cpu = f"/device-tree/cpus/cpu{i}"
    dt.set(p_cpu, "timebase-frequency", struct.pack("<Q", QEMU_FREQ))
    dt.set(p_cpu, "clock-frequency", struct.pack("<Q", QEMU_FREQ))
    dt.set(p_cpu, "fixed-frequency", struct.pack("<Q", QEMU_FREQ))
    dt.set(p_cpu, "state", b"running\x00" if i == 0 else b"waiting\x00")

# Remap /arm-io ranges to non-zero base 0x08000000
dt.set("/device-tree/arm-io", "ranges", struct.pack("<QQQ", 0, 0x08000000, 0x38000000))
dt.set("/device-tree/arm-io/uart0", "reg", struct.pack("<QQ", 0x01000000, 0x1000))
dt.set("/device-tree/arm-io/gic", "reg", struct.pack("<QQQQQQ", 0x0, 0x10000, 0xa0000, 0x400000, 0x80000, 0x10000))
dt.set("/device-tree/arm-io/pl031-rtc", "reg", struct.pack("<QQ", 0x01010000, 0x1000))
for drop in ("pcie", "aes", "avp-ctrr", "avp-rtc", "avp-sealed-registers", "gfx", "pl061-buttons", "pvpanic"):
    dp = f"/device-tree/arm-io/{drop}"
    if dp in dt.children.get("/device-tree/arm-io", []):
        dt.children["/device-tree/arm-io"].remove(dp)
        del dt.nodes[dp]
if "/device-tree/port-virtual-1" in dt.children.get("/device-tree", []):
    dt.children["/device-tree"].remove("/device-tree/port-virtual-1")
    del dt.nodes["/device-tree/port-virtual-1"]

dt_blob = dt.serialize()
(WORK / "vma2_qemu.dt").write_bytes(dt_blob)
print(f"[DT] vma2_qemu.dt: {len(dt_blob)} B | TC={TC_PA:#x} ({TC_SZ} B) | RD={RD_PA:#x} ({RD_SZ>>20} MiB) | TOP_KD={TOP_KD:#x}")

# 3. Build macOS 27 boot_args struct
ba = bytearray(0x1000)
struct.pack_into("<HH", ba, 0, 2, 2)
struct.pack_into("<QQQQ", ba, 8, VIRT_BASE, PHYS_BASE, MEM_SIZE, TOP_KD)
dt_va = VIRT_BASE + (DT_PA - PHYS_BASE)
struct.pack_into("<Q", ba, 0x60, dt_va)
struct.pack_into("<I", ba, 0x68, len(dt_blob))
cmdline = b"debug=0x14e serial=3 -v -noprogressonce keepsyms=1 -vm_compressor_wk_sw rd=disk1s1 -s"
ba[0x6c:0x6c + len(cmdline)] = cmdline
struct.pack_into("<Q", ba, 0x470, 0)
struct.pack_into("<Q", ba, 0x478, MEM_SIZE)
(WORK / "vma2_boot_args.bin").write_bytes(ba)

# 4. Boot in QEMU virt (-cpu cortex-a76, EL2 virtualization=on, GICv3)
cmd = [
    "qemu-system-aarch64",
    "-M", f"virt,virtualization=on,gic-version={2 if ARGS.gicv2 else 3}",
    "-cpu", "cortex-a76",
    "-smp", "4",
    "-m", "4G",
    "-nographic",
    "-kernel", str(WORK / "vma2_el2.bin"),
    "-device", f"loader,file={KC_IMG},addr=0x43004000,force-raw=on",
    "-device", f"loader,file={WORK / 'vma2_qemu.dt'},addr=0x48200000,force-raw=on",
    "-device", f"loader,file={WORK / 'vma2_boot_args.bin'},addr=0x48280000,force-raw=on",
    "-device", f"loader,file={TC_IMG},addr={TC_PA:#x},force-raw=on",
    "-device", f"loader,file={RD_IMG},addr={RD_PA:#x},force-raw=on",
]
print("[QEMU] Booting macOS 27.2.1 (26B131) APFS disk1s1 + Pure-EL1 (e) shim...", flush=True)
import time
log_f = open("/tmp/vma2_live.log", "wb")
proc = subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=log_f, stderr=subprocess.STDOUT)
try:
    time.sleep(75)
    proc.stdin.write(b"\nuname -a; ls -la /; cat /System/Library/CoreServices/SystemVersion.plist\n")
    proc.stdin.flush()
    time.sleep(20)
finally:
    proc.terminate()
    try: proc.wait(timeout=5)
    except Exception: proc.kill()
    log_f.close()
print(Path("/tmp/vma2_live.log").read_text(errors="replace"))
