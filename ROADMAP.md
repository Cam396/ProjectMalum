# macOS 27.2.1 on Raspberry Pi 5 — WIP Engineering Roadmap

> **Current Milestone:** `v0.1.0-pi5-macos27-wip` (Boot 56 — `RavynV3DMetal v32`)
>
> Stock Apple **macOS 27.2.1 Golden Gate (`26B131`)** boots live on bare-metal **4-core Raspberry Pi 5 (`BCM2712`, 8 GB, `HCR_EL2.VM = 0`)** to a complete, unscrambled 16:9 Aqua desktop (`WindowServer`, `Finder`, `Dock`, `ControlCenter`, `SystemUIServer`, `MenuBarAgent`, `WallpaperAgent`, `WindowManager`, `NotificationCenter`, `loginwindow`) with **0 crashes** and **0 unimplemented Metal stubs OS-wide**.

This roadmap tracks **what is left** to turn this verified bare-metal desktop breakthrough into a fast, interactive, hardware-accelerated macOS 27 environment on Raspberry Pi 5 — and to generalize it to other ARM64 single-board computers.

---

## P0 — Interactive Bare-Metal Usability (Next Immediate Milestones)

### 1. Live USB Keyboard & Mouse Input (RP1 PCIe + xHCI HID)
- **Current state:** Interaction is via RP1 PL011 UART shell (`J14` / `pico-pi5-bmc`) and host helper scripts; USB ports on Pi 5 are not yet attached to XNU's USB/HID stack.
- **What's needed:**
  - Expose the BCM2712 → RP1 PCIe x4 link (`0x1f00000000` / RP1 BARs `0x1c00000000..0x1f00000000`) and RP1 MSI-X interrupt routing to XNU, OR bring up RP1's dual USB 3.0 xHCI controllers (`0x1f00200000` / `0x1f00300000`) via a clean `pi5_kext` xHCI/HID transport.
  - Attach `IOUSBHostFamily` / `IOHIDFamily` so standard USB keyboards, mice, and trackpads drive `WindowServer`'s live cursor, Dock clicks, Spotlight, and Terminal directly.
- **Done criteria:** Physical USB mouse moves the cursor smoothly across the Aqua desktop and physical USB keyboard types into Finder / Terminal without UART intervention.

### 2. Native `1920×1080` HDMI Scanout & Hardware Display Flip
- **Current state:** Early boot uses a `1024×768×32` fallback/HDMI framebuffer (`display_bcm2712.cpp`), while `WindowServer` composites into a `1920×1080` Metal swapchain that we capture/scale cleanly (`pi5-macos27-desktop.png`).
- **What's needed:**
  - Upgrade VideoCore Mailbox framebuffer allocation (`mbox::alloc_framebuffer`) and `boot_args.Video` to negotiate native **`1920×1080×32`** (EDID-aware, with clean fallback to `1280×720` / `1024×768`).
  - Wire `RavynV3DMetal`'s `presentDrawable:` directly to double-buffered HDMI scanout (via `IOAccelV3DUserClient` zero-copy FB mapping + mailbox virtual-offset page flip) with VSync pacing.
- **Done criteria:** Plugging an HDMI monitor directly into Raspberry Pi 5 shows the live, unscaled `1920×1080` macOS 27 desktop updating in real time at smooth frame rates.

### 3. Real Wall-Clock Time (RTC + NTP)
- **Current state:** `/arm-io/pl031-rtc` currently points to BCM2712's read-only 1 MHz `SYS_TIMER` (`0x10_7c00_3000`), which unblocks `bsd_init` / `APFS` / `IOSurfaceRoot` cleanly, but the menu bar clock resets to epoch (`Wed Dec 31`).
- **What's needed:**
  - Add a clean `IORTC` driver reading/writing the Pi 5's onboard `PCF85063` RTC (via VideoCore mailbox / I2C) or seeded at boot from `pico-pi5-bmc` / `config.txt`, plus automatic `timed` NTP sync once Ethernet is online.
- **Done criteria:** Menu bar clock and APFS timestamps reflect accurate UTC/local wall-clock time across reboots.

---

## P1 — Full Hardware-Accelerated Metal GPU Pipeline (`air2v3d` Live Integration)

### 4. Wire `air2v3d` Directly into `RavynV3DMetal.bundle` & V3D 7.1.7 CLE
- **Current state:**
  - `pi5_kext/v3d71_hw.cpp` already drives physical VideoCore VII (`V3D 7.1.7`) at `1.0 GHz` (`3,185–3,435 MB/s` TFU hardware blit, `246.4 GFLOPS` CSD FP32 compute, 4 GiB GPU MMU, CLE `CT0`/`CT1` queues verified).
  - `arm64/macos27-pi5/air2v3d/` already compiles **`33 / 33` (100%)** stock macOS 27 `SkyLightShaders.air64.metallib` shaders into V3D 7.1.7 64-bit QPU machine code at 4× thread occupancy with zero spills.
  - However, `RavynV3DMetal.m` (`v32`) currently composites the live desktop using a CPU-coherent 2D bilinear & separable Liquid Glass renderer for guaranteed correctness while the runtime shader/CLE bridge is unfinished.
- **What's needed:**
  - Cross-compile `air2v3d` (with static Mesa `broadcom/compiler` + `nir`) for Darwin `arm64` / `arm64e` (or run an on-device shader compilation cache daemon) and invoke it from `-[RavynV3DMTLDevice newLibraryWithData:error:]` and `newRenderPipelineStateWithDescriptor:error:`.
  - Map Metal vertex/fragment buffers, textures (`RGBA8`, `BGRA8`, `RGBA16Float`, `RGB10A8_2P_XR10`), samplers, and uniform streams directly to V3D 7.1.7 TMU descriptors and `CT0`/`CT1` tile-binning/rendering command lists submitted via `IOAccelV3DUserClient`.
  - Re-enable hardware Metal for client processes (`CoreImage`, `QuartzCore`, `WallpaperSonomaExtension` / Aerials, WebKit, 3D apps) once real shaders execute on the 16 QPUs.
- **Done criteria:** `WindowServer` executes real compiled Apple `SkyLight` QPU shaders on VideoCore VII hardware at 60 fps, including dynamic Liquid Glass refraction/blur and 3D Metal test apps.

---

## P2 — Networking, Fast Storage & Audio

### 5. RP1 Gigabit Ethernet (`MACB`) & Wi-Fi/Bluetooth
- **Current state:** Gigabit Ethernet works in Pi 5's EEPROM bootloader for TFTP netbooting, but macOS 27 does not yet have an `IONetworkingFamily` driver for the RP1 Cadence `MACB` (`0x1f00100000`) Ethernet controller.
- **What's needed:**
  - Implement an `IOEthernetController` subclass in `pi5_kext` for RP1 `MACB` + `BCM54213PE` PHY (DMA ring buffers + link-state polling/IRQ), exposing `en0` natively to `configd` / DHCP / `mDNSResponder` / `Safari`.
  - Follow up with CYW43455 SDIO Wi-Fi / UART Bluetooth bring-up.

### 6. BCM2712 PCIe Gen 3 NVMe Boot (`IONVMeFamily`)
- **Current state:** `config.pi5.txt` already enables `dtparam=pciex1` + `dtparam=pciex1_gen=3`, and `inject_el1_shim.py` already includes the portable GICv2m + `IOPCIFamily` capability-walk fixes. Currently macOS 27 boots from microSDXC via `RavynPi5SDHCI` (`50 MHz`).
- **What's needed:**
  - Expose BCM2712 PCIe RC1 (`0x10_0011_0000`) ECAM + outbound/inbound DMA windows + MSI controller in DeviceTree / `pi5_kext` so Apple's stock `IONVMeFamily` attaches directly to M.2 NVMe SSDs on a Pi 5 HAT.
  - Expected impact: 5–10× faster boot, `dyld` page-in, and app launch times.

### 7. Audio (USB Audio & HDMI Audio)
- **Current state:** No audio output device published yet.
- **What's needed:**
  - USB Audio Class devices will work automatically via Apple's stock `AppleUSBAudio` once P0 RP1 xHCI is up.
  - Add BCM2712 HDMI audio `IOAudioEngine` support for direct monitor/TV audio.

---

## P3 — Userspace Polish, Toolchain Packaging & Multi-Board Portability

### 8. Interactive App Suite & `arm64e` Edge-Case Hardening
- Validate interactive launch & stability of core macOS 27 apps once HID + Networking are up: **Terminal**, **Finder** windows, **Activity Monitor**, **System Settings**, **Safari / WebKit**, **Chess / Metal 3D benchmarks**, and **Apple Account / iCloud** sign-in on `vma2`.
- Complete any remaining ARMv8.3/8.4 edge instructions encountered by heavy apps (`FCMLA`/`FCADD`, `FLAGM`, `MAP_JIT` / `pthread_jit_write_protect_np` stress tests in `JavaScriptCore`).

### 9. One-Command Reproducible Builder
- Consolidate the multi-step IPSW extraction, kernelcache translation, `pi5_kext` compilation, `RavynV3DMetal` bundling, TrustCache merge, and microSD/NVMe provisioning scripts into a single clean CLI (`build_all.py`) with deterministic SHA-256 verification and zero hardcoded local paths.

### 10. General ARM64 SBC Portability (Orange Pi 5 / RK3588 & Beyond)
- **Orange Pi 5 / Banana Pi M7 (`RK3588`):** Native 16 KiB pages + native GICv3 + native ATF PSCI + Mali-G610 (`air2pan` via Mesa `panthor`/`valhall`) — reuse `xlate_vma2_kc.py`, `ravyn_arm64e_el1_shim.c`, and `vma2_el2` with minimal DT changes.
- **4 KiB-only ARM64 SoCs (Snapdragon / older Kryo):** Optional 16K→4K page-table bridge documented in [MACOS-27-PI5-PORTING-GUIDE.md](MACOS-27-PI5-PORTING-GUIDE.md).
