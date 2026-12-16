# Project Malum — Engineering Roadmap (WIP)

**Project Malum** runs genuine Apple Silicon **macOS 27.2.1 (Golden Gate, `26B131`)** bare-metal at **pure EL1 (`HCR_EL2.VM = 0`)** on **Raspberry Pi 5 (`BCM2712`)** with native **Broadcom VideoCore VII (`V3D 7.1.7`, 16-QPU @ 1.0 GHz)** Metal GPU acceleration.

---

## Completed Milestones

- [x] **Pure-EL1 `arm64e` → ARMv8.2-A Static Binary Translation (`malum-xlate`):** Zero Stage-2 virtualization (`HCR_EL2.VM = 0`), zero hypervisor traps, 4-core Cortex-A76 SMP at full native speed.
- [x] **Clean-Room C++20 BCM2712 Kernel Driver Suite (`malum-kext`):** Native `SDHCI` APFS root volume boot (`Macintosh HD` + `Data` + System Cryptex), VideoCore Mailbox, `1920×1080` HDMI negotiation, and full `V3D 7.1.7` GPU kernel driver (`4 GiB` MMU, `2,048` BOs, coalescing VA free-list, `2 MiB` OOM tile pool, zero-copy `IOSurface` import, single-syscall `SUBMIT_CL_BATCH`).
- [x] **Full macOS 27.2.1 Aqua Desktop (`WindowServer` + `Finder` + `Dock` + `WallpaperAgent`):** Real 4K Golden Gate wallpaper, transparent Menu Bar, 20 crisp Dock icons + Trash inside frosted Liquid Glass pill, NotificationCenter, Plane-1 anti-aliased Finder shadows, **0 crashes, 0 Metal stubs**.
- [x] **True Hardware Broadcom VideoCore VII (`V3D 7.1.7`) 16-QPU Metal 3D / 2D / Compute Engine (`malum-metal`):**
  - 29 Mesa-compiled 16-QPU SIMD16 shaders (4× occupancy, 0 spills): 3D Blinn-Phong Lit, 3D Blinn-Phong Textured, 2D Bilinear BGRA8, 2D Bilinear `RGBA16Float`→sRGB, 2D 2-Plane `RGB10A8_2P_XR10`, 2D 5-Tap Liquid Glass, 2D Solid, and CSD Compute (`cs_saxpy_f32`, `cs_fill_u32`).
  - Live hardware 3D verified on physical Raspberry Pi 5 silicon: perspective-correct bilinear texturing, Blinn-Phong specular lighting, hardware 32-bit float Z-buffer, hardware backface culling, and hardware alpha blending at **226.1 FPS (720p, 314.0 HW-FPS)** / **115.3 FPS (1080p, 138.5 HW-FPS)**.
- [x] **Apple Metal AIR → Mesa NIR → V3D 7.1.7 Compiler (`malum-air2v3d`):** Compiles **33 / 33 (100%)** stock macOS 27 `SkyLightShaders.air64.metallib` shaders into 4× threaded V3D 7.1.7 QPU machine code with 0 spills.

---

## P0 — Interactive Desktop & Hardware I/O

### 1. Native RP1 USB 3.0 xHCI Keyboard & Mouse HID
- [x] RP1 dual xHCI (`0x1f00200000` / `0x1f00300000`) driven by `malum-kext/xhci_rp1.cpp`, publishing native `IOHIDDevice` keyboard and mouse to `WindowServer` (#4); hubs, Caps Lock LED and safe hot-plug (#16).
- [x] Pi 5 power button as a HID Consumer Control Power key: holding it ~2.5 s shows macOS's shut-down dialog; the firmware's >5 s hard power-off still works (#18).
- [ ] Apple's own `AppleUSBXHCIPCI` stack (opt-in, `malum_usb=apple`): tested only with a full-speed keyboard and mouse; storage, hubs and USB 3 still to test before it can become the default.

### 2. Zero-Copy Hardware HDMI Double-Buffered VSync Scanout
- [x] Desktop over native HDMI through Apple's `IOMobileFramebufferLegacy` (`malum-kext/iomfb_pi5.cpp`): 1080p from the monitor's EDID at 60 Hz, double-buffered. On hardware the scanout keeps up at 23–52 swaps/s, ~60 µs per compose.
- [ ] Wire `malum-metal` `presentDrawable:` directly to the scanout via VideoCore VII hardware **TFU** (`3.17–3.43 GB/s`) + mailbox virtual-offset page flip.
- [ ] Live GPU desktop path (`malum_gpud`, experimental): draws real desktop frames, but every UI change takes ~5 s because `malum_gpud` drains draws more slowly than WindowServer issues them (WindowServer blocks on the full request FIFO), and areas whose draws were refused stay black until redrawn. Desktop pipeline manifest still growing.

### 3. Real Wall-Clock Time (RTC + NTP)
- [x] Native `IORTC` driver for the Pi 5's DA9091 PMIC RTC via VideoCore mailbox (`malum-kext/rtc_bcm2712.cpp`), replacing the read-only `SYS_TIMER` shim.
- [ ] Automatic `timed` NTP sync now that Ethernet is online (needed on boards without the optional RTC battery).
- [ ] mDNS / Bonjour (`.local` names) over `en0`.

---

## P1 — Full Dynamic Runtime `malum-air2v3d` & Hardware UIF Textures

### 4. On-Device Runtime `malum-air2v3d` Shader Compilation for Arbitrary Metal Apps & Games
- Cross-compile `malum-air2v3d` (+ static Mesa `broadcom/compiler` + `nir`) for Darwin `arm64`/`arm64e` and invoke it directly from `-[MalumV3DMTLDevice newLibraryWithData:error:]` and `newLibraryWithSource:options:error:`.
- Enables **arbitrary third-party Metal 3D games, WebKit/Safari, CoreImage, QuartzCore, and Apple Aerial wallpapers** to compile stock `.metallib` / AIR bitcode live into VideoCore VII 16-QPU machine code on-device with persistent disk shader caching.

### 5. Full Mipmap Chains & Anisotropic Filtering on Hardware TMU UIF
- [x] TFU 5-level UIF mipmaps + 16× anisotropic TMU trilinear filtering, verified live in the hardware 3D benchmark.
- [ ] Use VideoCore VII's hardware TFU engine to convert resident textures from linear raster to Broadcom **UIF** tiled layout and sample via V3D 7.1.7 hardware TMU bilinear/trilinear/anisotropic units (`TEXTURE_SHADER_STATE`) for maximum 3D game fill-rate and mipmapping.

---

## P2 — Networking, Fast Storage & Audio

### 6. RP1 Gigabit Ethernet (`MACB`) & Wi-Fi/Bluetooth
- [x] `IOEthernetController` for RP1 Cadence `MACB` (`0x1f00100000`) + `BCM54213PE` PHY: native `en0` (SSH verified) at `920.5 Mbps` RX / `864.9 Mbps` TX; PHY reset and auto-negotiation (#3), board MAC from firmware (#6).
- [ ] CYW43455 SDIO Wi-Fi (experimental): firmware boot, scan and WPA2-PSK join over `en1` work, at about 2 MB/s.
- [ ] Bluetooth.

### 7. BCM2712 PCIe Gen 3 NVMe Boot (`IONVMeFamily`)
- [x] PCIe1 link bring-up for NVMe, Gen 1–3 selectable with `pi5_pcie_gen=` (#8), and a bootable NVMe image built on a Mac with `build_nvme_image.py` (#14). macOS 27.2.1 runs to the desktop from an APFS root on NVMe; firmware and the kernel image still load from the SD card's boot partition.
- [ ] Throughput: measured 90 MB/s read / 40 MB/s write at `pi5_pcie_gen=3`, against an 800+ MB/s target.

### 8. HDMI Audio (`CoreAudio`)
- Implement `IOAudioEngine` over BCM2712 HDMI audio so macOS system sounds, media playback, and games output native digital audio.

---

## P3 — Portability Beyond Raspberry Pi 5

- Generalize `malum-xlate` + `malum-kext` cleanly across standard ARMv8.2+ SBCs and non-Apple ARM64 laptops (RK3588, Snapdragon X / Oryon, NVIDIA Orin, Radxa / Orange Pi) via clean board-support manifests.
