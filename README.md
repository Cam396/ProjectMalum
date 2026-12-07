# macOS 27.2.1 (Golden Gate) on Bare-Metal Raspberry Pi 5 — *ravynOS Bring-Up Lab*

> [!WARNING]
> **Status: Active Work in Progress (WIP — Milestone Pre-Release `v0.1.0-pi5-macos27-wip`)**
>
> Genuine stock Apple **macOS 27.2.1 Golden Gate (`26B131`)** now boots live on bare-metal **4-core Raspberry Pi 5 (`BCM2712`, 8 GB)** to a full, unscrambled 16:9 Aqua desktop with **zero crashes** and **zero unimplemented Metal stubs OS-wide** — running in **pure EL1 (`HCR_EL2.VM = 0`, zero Stage-2 virtualization / zero microKVM)**.
>
> This is **not** yet a daily-driver OS: `RavynV3DMetal` currently renders the live desktop via a CPU-coherent 2D Metal compositor while runtime integration of our `air2v3d` V3D 7.1.7 shader compiler (`33/33` SkyLight shaders compiled offline) is in progress; USB keyboard/mouse HID, networking, native `1920×1080` HDMI flip, audio, and RTC clock sync are still WIP. See **[What's Left (WIP Roadmap)](#whats-left-wip-roadmap)** and **[ROADMAP.md](ROADMAP.md)**.

![macOS 27.2.1 Golden Gate Aqua Desktop running live on bare-metal Raspberry Pi 5](docs/assets/pi5-macos27-desktop.png)

*Live Boot 56 capture (`1280×720` lossless PNG from `WindowServer`'s `1920×1080` swapchain on physical Raspberry Pi 5, `BCM2712`, `RavynV3DMetal v32`): real 4K Golden Gate sunset wallpaper rendered natively by Apple's `WallpaperAgent` + `WallpaperImageExtension`, transparent Menu Bar (` Finder File Edit View Go Window Help … Search ControlCenter Clock`), 20 pixel-perfect macOS 27 Dock icons + Trash inside a frosted Liquid Glass pill blurring the live wallpaper, NotificationCenter banner, and Finder volume icons with Plane-1 anti-aliased shadows. **0 crashes · 0 Metal stubs.***

---

## Highlights & Key Breakthroughs

| Metric / Subsystem | Verified Live on Bare-Metal Raspberry Pi 5 (`BCM2712`) |
|---|---|
| **Guest OS** | Stock Apple **macOS 27.2.1 Golden Gate (`26B131`)**, `Darwin Kernel Version 27.2.0` (`RELEASE_ARM64_VMAPPLE` / `vma2`) |
| **Virtualization Mode** | **Pure EL1 (`HCR_EL2.VM = 0`)** — native 16 KiB hardware page tables, **zero** Stage-2 microKVM overhead |
| **CPU & SMP** | **4× ARM Cortex-A76 @ 2.7 GHz** (`hw.ncpu = 4`), `54 MHz` Virtual Timer IRQs, `pmap_startup` 8–20 ms |
| **Memory & Storage** | **7.45 GB RAM** (`447k` 16 KiB pages), `50 MHz` BCM2712 SDHCI microSDXC (`160 GiB` APFS Volume Group: `Macintosh HD` + `Data` + `Preboot` + `VM` + `Cryptex1,SystemOS`) |
| **Interrupt Controller** | **Native `AppleARMGICv2` (`ARM,gicv2`)** built directly into Apple's `vma2` kernelcache + 5 runtime GIC-400 bugfixes in our Pure-EL1 shim (zero EL2 GIC bridge!) |
| **`arm64e` → ARMv8.2-A** | **538,696** kernel PAC/v8.3+ instructions statically rewritten 1:1 in 1.5 s + **5.1 KiB Pure-EL1 `(e)` shim** (page-once userspace rewriter + Tier-3 `LDRAA`/`LDAPUR`/`SHA3`/`JSCVT`) |
| **GPU Silicon (`pi5_kext`)** | **Broadcom VideoCore VII (`V3D 7.1.7`) @ 1.0 GHz** (`16` QPUs / SIMD16): **`3,185–3,435 MB/s`** TFU blit, **`246.4 GFLOPS`** CSD FP32 compute verified live inside macOS 27 |
| **Metal Shader Compiler (`air2v3d`)** | Clean-room C++20 LLVM AIR → Mesa NIR → V3D 7.1.7 QPU compiler: **`33 / 33` (100%)** stock macOS 27 `SkyLightShaders.air64.metallib` shaders compiled offline at 4× thread occupancy, 0 spills |
| **Aqua Desktop (Boot 56)** | Concurrent `WindowServer`, `Finder`, `Dock`, `ControlCenter`, `SystemUIServer`, `MenuBarAgent`, `WallpaperAgent`, `WindowManager`, `NotificationCenter`, `loginwindow` — **0 crashes, 0 Metal stubs** |

---

## Architecture Overview

```mermaid
flowchart TD
    FW["Pi 5 EEPROM + VideoCore Firmware<br/>(TFTP Netboot / config.txt, 2.7 GHz ARM / 1.0 GHz V3D)"] --> EL2
    EL2["vma2_el2 Stub (~9.8 KB, HCR_EL2.VM = 0)<br/>4-Core SMP PoC Flush · PSCI Aff1 Relay · 3 vma2 Boot HVCs"] --> XNU
    XNU["Stock Apple kernelcache.release.vma2 (26B131)<br/>538,696 1:1 ARMv8.2-A Rewrites + 1-Module Merged TrustCache v2"] --> SHIM
    SHIM["Pure-EL1 Shim (5.1 KiB RX in disabled FairPlayIOKit)<br/>Tier-1 Page-Once arm64e Rewriter · Tier-3 LDRAA/SHA3/JSCVT · 5 GICv2 Fixes"] --> KEXT
    KEXT["Freestanding C++20 pi5_kext Suite<br/>BCM2712 SDHCI 50 MHz · VC Mailbox & Thermal Guard · V3D 7.1.7 IOGPU · IOBootFramebuffer"] --> APFS
    APFS["160 GiB APFS Volume Group (microSDXC)<br/>Macintosh HD + Data + Preboot + VM + Cryptex1,SystemOS"] --> LAUNCHD
    LAUNCHD["Darwin Bootstrapper /sbin/launchd → gui/501 Auto-Login"] --> WS
    WS["WindowServer + Universal RavynV3DMetal.bundle (v32)<br/>Finder · Dock · ControlCenter · WallpaperAgent · NotificationCenter"]
```

### Why `vma2` (`VirtualMac2,1`) Instead of M1 / A18 / M6?
Every Mac target inside Apple's Universal macOS 27.2.1 IPSW (`26B131`) shares the **exact same OS rootfs and `Cryptex1,SystemOS`** (identical Liquid Glass UI, frameworks, and apps). Only the kernelcache differs:
- **`kernelcache.release.vma2`** has **0 SPTM**, **0 TXM**, **0 SEP**, only **56** Apple IMPDEF `MSR/MRS` instructions, built-in **`AppleARMGICv2`**, and built-in **PL011 UART**.
- Even better: Apple explicitly supports Apple Account / iCloud sign-in on `VirtualMac2,1` without a physical SEP.
- Because `vma2` uses standard ARM architecture (`EL1`, `PSCI`, `GICv2/GICv3`, `PL011`, `PCIe`, `IOGPUFamily`), this architecture also generalizes directly to other 16 KiB-capable ARM64 SBCs (such as **Orange Pi 5 / RK3588** with native GICv3 + PSCI). See [MACOS-27-PI5-PORTING-GUIDE.md](MACOS-27-PI5-PORTING-GUIDE.md).

---

## Current Status: What Works vs. What's Left (WIP Roadmap)

### What Works Today (Verified on Bare-Metal Pi 5 — Boot 56)
- [x] **4-Core Cortex-A76 SMP** at `2.7 GHz` (`hw.ncpu = 4`) with `HCR_EL2.VM = 0` (no Stage-2 microKVM)
- [x] **Native `AppleARMGICv2` + `54 MHz` Virtual Timer IRQs** and SMP-safe `WFx` wake relay
- [x] **Pure-EL1 `arm64e` execution** of unmodified Apple system binaries & `dyld_shared_cache_arm64e` (`PAC`, `FEAT_ECV`, `FEAT_DIT`, `FEAT_SHA3`, `FEAT_JSCVT`, PAC-stripped `LDRAA/LDRAB`)
- [x] **50 MHz BCM2712 SDHCI driver** (`RavynPi5SDHCI`) reading/writing a full **160 GiB APFS Volume Group** (`Macintosh HD`, `Data`, `Preboot`, `VM`, `Cryptex1,SystemOS`)
- [x] **1-Module Merged TrustCache v2** (`18,870` entries) with custom thin/universal Mach-O CDHash injection under stock RELEASE AMFI
- [x] **Broadcom VideoCore VII (`V3D 7.1.7`) hardware bring-up** (`IOGPU` subclass, 4 GiB GPU MMU, `3.4 GB/s` TFU blit, `246.4 GFLOPS` CSD FP32 compute, thermal watchdog `82°C`/`72°C`)
- [x] **Offline `air2v3d` Metal shader compiler** compiling `33/33` (100%) stock `SkyLightShaders.air64.metallib` shaders to V3D 7.1.7 QPU machine code
- [x] **Full macOS 27.2.1 Aqua Desktop (`gui/501`)** via Universal `RavynV3DMetal.bundle` (`v32`): genuine 4K Golden Gate sunset wallpaper, transparent Menu Bar, 20 crisp Dock icons + Trash with frosted Liquid Glass, NotificationCenter cards, Finder desktop volumes, **0 crashes / 0 Metal stubs**
- [x] **Automated Pico WH Bare-Metal BMC (`pico-pi5-bmc`)**: live UART console, panic detection, open-drain `J2` hard/soft power cycling, DHCP + Gigabit TFTP netboot server

### What's Left (WIP Roadmap)
Full engineering details and acceptance criteria live in **[ROADMAP.md](ROADMAP.md)**.

| Priority | Area | Current State | What Remains |
|---|---|---|---|
| **P0** | **USB Keyboard & Mouse (RP1 xHCI HID)** | Serial shell + scripted HID hooks | Bring up RP1 PCIe root complex + `AppleUSBXHCI` (or clean RP1 xHCI kext) for live USB keyboard, mouse, and interactive cursor control |
| **P0** | **Native `1920×1080` HDMI Scanout & Flip** | `1024×768` fallback FB + `1920×1080` swapchain | Request native `1920×1080×32` HDMI mode from VideoCore Mailbox and wire zero-copy `WindowServer` present/VSync flip straight to HDMI scanout |
| **P0** | **Real-Time Wall Clock (RTC / NTP)** | Read-only 1 MHz `SYS_TIMER` stub (`Wed Dec 31`) | Wire Pi 5 onboard RTC (`PCF85063` / mailbox) + NTP sync once networking is live |
| **P1** | **Hardware-Accelerated Metal (`air2v3d` Live)** | CPU-coherent 2D Metal compositor (`v32`); `air2v3d` works offline (`33/33`) | Embed `air2v3d` into `RavynV3DMetal.bundle` + submit real V3D 7.1.7 CLE (`CT0`/`CT1`) render/compute lists to `RavynV3DAccelerator` for full 60 fps hardware Liquid Glass & 3D Metal |
| **P2** | **RP1 Gigabit Ethernet & Wi-Fi** | Netboot via Pi 5 EEPROM TFTP only | Port/write RP1 `MACB` (`IONetworkingFamily`) Gigabit Ethernet kext, then CYW43455 Wi-Fi/BT |
| **P2** | **PCIe Gen 3 NVMe Storage** | 50 MHz microSDXC (`RavynPi5SDHCI`) | Expose BCM2712 PCIe x1 Gen 3 ECAM + MSI-X so stock `IONVMeFamily` boots macOS 27 from an NVMe HAT (5–10× faster I/O) |
| **P2** | **Audio (HDMI / USB)** | Not yet wired | Bring up USB Audio (via RP1 xHCI) and HDMI audio |
| **P3** | **Interactive Apps, JIT & Other Boards** | Desktop daemons verified; zero crashes | Stress-test Terminal, Safari/WebKit (`MAP_JIT`), System Settings, Metal 3D benchmarks, remaining ARMv8.3 tail opcodes (`FCMLA`/`FLAGM`), and port to RK3588 (Orange Pi 5) |

---

## Documentation Map

### Flagship Track — macOS 27.2.1 Golden Gate on Bare-Metal Raspberry Pi 5
- **[MACOS-27-PI5-PORTING-GUIDE.md](MACOS-27-PI5-PORTING-GUIDE.md)** — Complete technical bring-up guide (Milestones 1–12), `vma2` boot contracts, GICv2 fixes, `pi5_kext`, `air2v3d`, `RavynV3DMetal`, and general ARM64 SBC porting checklist.
- **[ROADMAP.md](ROADMAP.md)** — Detailed prioritized WIP roadmap (P0–P3) for contributors.
- **[arm64/macos27-pi5/README.md](arm64/macos27-pi5/README.md)** — Developer reference for every script, EL2 stub, Pure-EL1 shim, `pi5_kext` C++20 driver, and `air2v3d` shader compiler.
- **[pico-pi5-bmc/README.md](pico-pi5-bmc/README.md)** — Raspberry Pi Pico WH automated BMC wiring (`J14` UART + `J2` power control), MicroPython firmware, and DHCP/TFTP netboot tooling.
- **[ARM64E-PI5-TRANSLATION-ARCHITECTURE.md](ARM64E-PI5-TRANSLATION-ARCHITECTURE.md)** — Deep-dive engineering specification for near-native `arm64e` → ARMv8.2-A translation on Cortex-A76.

### Earlier Bring-Up Tracks (Preserved History)
This repository grew out of a multi-stage macOS/Darwin userspace bring-up lab. Earlier milestones remain documented for reference:
- **ARM64 Big Sur (`11.6` / `20G165`) on Custom Darwin 19.6 / QEMU Pi 5 Core:** [arm64/README.md](arm64/README.md), [arm64/PI5-CORE.md](arm64/PI5-CORE.md), [arm64/ARM-BIGSUR.md](arm64/ARM-BIGSUR.md), [ARM-INSTALLED-BOOT-20261117.md](ARM-INSTALLED-BOOT-20261117.md), [ARM-GRAPHICS.md](ARM-GRAPHICS.md).
- **x86-64 Catalina (`10.15.7`) & Monterey (`12.7.6`) on ravynOS Darwin 19.6 in Stock VMware:** [PLAN.md](PLAN.md), [DESKTOP.md](DESKTOP.md), [RUN-GUI.md](RUN-GUI.md), [SYSTEM-REPORT.md](SYSTEM-REPORT.md), [MONTEREY-ABI.md](MONTEREY-ABI.md), [X64-REMAINING.md](X64-REMAINING.md), [NOTES.md](NOTES.md).

---

## Repository Structure

```text
.
├── README.md                                 # You are here
├── ROADMAP.md                                # Prioritized WIP roadmap (P0–P3)
├── MACOS-27-PI5-PORTING-GUIDE.md             # Full technical porting guide & Milestone 1–12 record
├── ARM64E-PI5-TRANSLATION-ARCHITECTURE.md    # Pure-EL1 arm64e -> ARMv8.2-A design spec
├── docs/assets/
│   └── pi5-macos27-desktop.png               # Verified Boot 56 live desktop screenshot (Pi 5)
├── arm64/macos27-pi5/
│   ├── README.md                             # Toolchain & component developer guide
│   ├── probe_macos27_ipsw.py                 # Range-fetch vma2 payloads from Apple's official CDN
│   ├── audit_vma2.py                         # ISA / PAC / SPTM / sysreg census across Apple targets
│   ├── xlate_vma2_kc.py                      # Static 1:1 arm64e -> ARMv8.2-A kernelcache rewriter
│   ├── ravyn_arm64e_el1_shim.c               # 5.1 KiB Pure-EL1 (e) + GICv2 + SHA3 + JSCVT shim
│   ├── inject_el1_shim.py                    # Injects EL1 shim + portable vma2 boot patches
│   ├── patch_boot12_tc.py / patch_boot26_full.py # TrustCache & SEP-less xART/AKS bring-up patchers
│   ├── vma2_el2.S / vma2_el2.c               # 9.8 KB 4-core SMP EL2 boot stub (HCR_EL2.VM = 0)
│   ├── pack_pi5_vma2.py                      # Bare-metal Pi 5 kernel_2712.img + TrustCache packer
│   ├── build_metal_bundle.py / build_metal_v3.py # Universal arm64+arm64e RavynV3DMetal.bundle builder
│   ├── config.pi5.txt                        # Reference Raspberry Pi 5 EEPROM/TFTP config.txt
│   ├── apfs_grow.c / fb_inspect.c / metal_probe.m # On-target macOS diagnostic & provisioning tools
│   ├── boot_vma2_qemu.py / boot_vma2_pcie.py # Reproducible QEMU Cortex-A76 bring-up harnesses
│   ├── pi5_kext/                             # Freestanding C++20 BCM2712 driver suite
│   │   ├── gen_vma2_kpi.py                   # Auto-resolves 50 XNU KPIs + 38 IOKit vtables
│   │   ├── build_pi5_kext.py                 # Cross-compiles & injects pi5_kext
│   │   ├── vc_mailbox.{hpp,cpp}              # VideoCore Property Mailbox + 82°C/72°C thermal guard
│   │   ├── sdhci_bcm2712.{hpp,cpp}           # 50 MHz BCM2712 SDHCI IOBlockStorageDevice
│   │   ├── v3d71_hw.{hpp,cpp}                # VideoCore VII V3D 7.1.7 MMU/TFU/CLE/CSD driver
│   │   ├── ravyn_v3d_service.{hpp,cpp}       # IOGPU subclass & IOAccelV3DUserClient
│   │   └── display_bcm2712.{hpp,cpp}         # HDMI / fallback framebuffer + IOBootFramebuffer
│   └── air2v3d/                              # Clean-room C++20 Metal AIR -> Mesa NIR -> V3D QPU compiler
├── pico-pi5-bmc/
│   ├── README.md                             # Pico WH BMC wiring, flashing, and CLI usage
│   ├── firmware/                             # MicroPython BMC firmware (main.py, config.py)
│   └── host/
│       ├── RavynV3DMetal.m                   # Universal macOS 27 Metal.framework plugin (v32)
│       ├── RavynV3DVulkan.c                  # Experimental VideoCore VII Vulkan ICD
│       ├── pico_pi5_bmc.py                   # USB + Wi-Fi host BMC CLI
│       ├── pi5_dhcp_server.py / pi5_tftp_server.py # Zero-dependency Pi 5 netboot servers
│       └── pi5_grab_screenshot.py / pi5_hid_send.py # Capture & HID helpers
├── arm64/                                    # Earlier Big Sur ARM64 / QEMU Pi 5 Core track
├── patches/                                  # Earlier x86-64 ravynOS / XNU bring-up diffs
└── tools/                                    # Earlier x86-64 diagnostic & verification tools
```

---

## Quick Start (Build & Boot Overview)

> [!IMPORTANT]
> **No proprietary Apple software is included in this repository.** You must supply your own legitimately obtained Apple macOS 27.2.1 (`26B131`) Universal IPSW (`UniversalMac_27.2.1_26B131_Restore.ipsw`).

### Hardware Requirements
- **Raspberry Pi 5 (8 GB recommended)** with Active Cooler and 5V/5A USB-C PSU
- **128 GB or 256 GB microSDXC card** (or NVMe HAT once PCIe storage is completed)
- **Debug UART adapter** — either a **Raspberry Pi Pico WH** running [`pico-pi5-bmc`](pico-pi5-bmc/README.md) (recommended for automated power cycling + serial capture) or a standard 3.3V USB-UART cable wired to Pi 5 `J14`
- **Direct Gigabit Ethernet cable** to your Linux/WSL/Windows build host for TFTP netbooting `kernel_2712.img`

### High-Level Pipeline
Detailed step-by-step instructions are in **[arm64/macos27-pi5/README.md](arm64/macos27-pi5/README.md)** and **[MACOS-27-PI5-PORTING-GUIDE.md](MACOS-27-PI5-PORTING-GUIDE.md)**:

1. **Extract `vma2` payloads from your Apple IPSW:** `probe_macos27_ipsw.py` / `fetch_macos27_rootfs.py`
2. **Rewrite kernel `arm64e` → ARMv8.2-A (1:1 static):** `xlate_vma2_kc.py`
3. **Auto-resolve KPIs & build `pi5_kext`:** `pi5_kext/gen_vma2_kpi.py` → `pi5_kext/build_pi5_kext.py`
4. **Inject Pure-EL1 `(e)` + GICv2 shim & boot patches:** `inject_el1_shim.py` + `patch_boot26_full.py`
5. **Cross-compile Universal `RavynV3DMetal.bundle` (`v32`):** `build_metal_v3.py`
6. **Pack `kernel_2712.img` + 1-module merged TrustCache v2:** `pack_pi5_vma2.py`
7. **Netboot over Gigabit TFTP:** `pico-pi5-bmc/host/pi5_dhcp_server.py` + `pi5_tftp_server.py` + `pico_pi5_bmc.py`

---

## Legal Notice & License

- All original code, drivers, build scripts, shims, compiler code, and documentation in this repository are licensed under the **MIT License** — see [LICENSE](LICENSE).
- Third-party upstream licenses and attributions are documented in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
- **Apple, macOS, Darwin, Metal, Finder, and Apple Silicon are trademarks of Apple Inc.** This project is an independent open-source research and hardware-bring-up effort and is **not** affiliated with or endorsed by Apple Inc. No proprietary Apple binaries, IPSWs, kernelcaches, frameworks, or cryptographic keys are hosted or redistributed here.
