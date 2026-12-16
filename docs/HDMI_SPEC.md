# BCM2712 (Raspberry Pi 5) Dual-Display, 4K60 & 1440p144 Hardware Specification

This document is a **clean-room hardware-facts specification** for Project Malum Track 3 (`pectin2/display`).
It records only public hardware facts (physical addresses, register offsets, bit-field meanings, clock equations,
protocol tags, and display standards) with citations. It contains **no Linux kernel code structure or tables** and
**no Pectin HDMI code**. A clean-room implementer may use only this document and the existing Project Malum
repository to author `malum-kext/hdmi_bcm2712_clean.hpp` and its host unit tests.

## 1. Firmware-Only Route: VideoCore Property Mailbox & `config.txt`

### 1.1 Property Mailbox Transport

- **MMIO base (BCM2712)**: `0x107c013880` (`malum-kext/vc_mailbox.cpp`).
- **Property channel**: Channel `8` (`kPropChannel = 8u`), 16-byte aligned DMA buffer (`malum-kext/mbox_protocol.hpp`).
- **Reference**: Raspberry Pi Firmware Wiki — *Mailbox property interface* (`https://github.com/raspberrypi/firmware/wiki/Mailbox-property-interface`) and Raspberry Pi firmware tag registry (`include/soc/bcm2835/raspberrypi-firmware.h`).

### 1.2 Documented Display & Framebuffer Property Tags

| Tag ID | Name | Request Payload | Response Payload | Citation |
|---|---|---|---|---|
| `0x00030020` | `GET_EDID_BLOCK` | `u32 block_num` (4 B) | `u32 block_num`, `u32 status` (0=ok), `u8 edid[128]` (136 B) | RPi Firmware Wiki (Mailbox property interface) |
| `0x00030023` | `GET_EDID_BLOCK_DISPLAY` | `u32 block_num`, `u32 display_id` (8 B) | `u32 block_num`, `u32 status`, `u8 edid[128]` (136 B) | RPi firmware header `RPI_FIRMWARE_GET_EDID_BLOCK_DISPLAY` |
| `0x00040001` | `ALLOCATE_BUFFER` | `u32 alignment` (4 B) | `u32 bus_addr`, `u32 size_bytes` (8 B) | RPi Firmware Wiki (Mailbox property interface) |
| `0x00040002` | `BLANK_SCREEN` | `u32 state` (0=off, 1=on) (4 B) | `u32 state` (4 B) | RPi Firmware Wiki (Mailbox property interface) |
| `0x00040003` | `GET_PHYSICAL_WH` | empty (0 B) | `u32 width`, `u32 height` (8 B) | RPi Firmware Wiki (Mailbox property interface) |
| `0x00040008` | `GET_PITCH` | empty (0 B) | `u32 pitch_bytes` (4 B) | RPi Firmware Wiki (Mailbox property interface) |
| `0x00040013` | `FRAMEBUFFER_GET_NUM_DISPLAYS` | empty (0 B) | `u32 num_displays` (4 B) | RPi firmware header `RPI_FIRMWARE_FRAMEBUFFER_GET_NUM_DISPLAYS` |
| `0x00040014` | `FRAMEBUFFER_GET_DISPLAY_SETTINGS` | `u32 display_num` (4 B) | `u32 display_num`, `u32 width`, `u32 height`, `u32 pitch`, `u32 depth`, `u32 virtual_width`, `u32 virtual_height`, `u32 pixel_order` (up to 32 B) | RPi firmware header `RPI_FIRMWARE_FRAMEBUFFER_GET_DISPLAY_SETTINGS` |
| `0x00040016` | `FRAMEBUFFER_GET_DISPLAY_ID` | `u32 index` (4 B) | `u32 display_id` (4 B; HDMI0=`2`, HDMI1=`7`) | RPi firmware header `RPI_FIRMWARE_FRAMEBUFFER_GET_DISPLAY_ID` |
| `0x00048003` | `SET_PHYSICAL_WH` | `u32 width`, `u32 height` (8 B) | `u32 width`, `u32 height` (8 B) | RPi Firmware Wiki (Mailbox property interface) |
| `0x00048004` | `SET_VIRTUAL_WH` | `u32 width`, `u32 height` (8 B) | `u32 width`, `u32 height` (8 B) | RPi Firmware Wiki (Mailbox property interface) |
| `0x00048005` | `SET_DEPTH` | `u32 bpp` (4 B) | `u32 bpp` (4 B) | RPi Firmware Wiki (Mailbox property interface) |
| `0x00048006` | `SET_PIXEL_ORDER` | `u32 order` (0=BGR, 1=RGB) (4 B) | `u32 order` (4 B) | RPi Firmware Wiki (Mailbox property interface) |
| `0x00048009` | `SET_VIRTUAL_OFFSET` | `u32 x`, `u32 y` (8 B) | `u32 x`, `u32 y` (8 B) | RPi Firmware Wiki (Mailbox property interface) |
| `0x0004800e` | `FRAMEBUFFER_SET_VSYNC` | `u32 dummy` (4 B) | `u32 status` (4 B) | RPi firmware header `RPI_FIRMWARE_FRAMEBUFFER_SET_VSYNC` |
| `0x00048013` | `FRAMEBUFFER_SET_DISPLAY_NUM` | `u32 display_num` (4 B) | `u32 display_num` (4 B) | RPi firmware header `RPI_FIRMWARE_FRAMEBUFFER_SET_DISPLAY_NUM` |

### 1.3 Firmware Display Selection & Atomicity

- Firmware display indices are compacted (`0 .. num_displays - 1`). Index `0` may correspond to either HDMI0 (`display_id = 2`) or HDMI1 (`display_id = 7`), discovered via `FRAMEBUFFER_GET_DISPLAY_ID (0x00040016)`.
- Because `FRAMEBUFFER_SET_DISPLAY_NUM (0x00048013)` mutates the firmware's active display cursor, multi-display operations (`ALLOCATE_BUFFER`, `SET_VIRTUAL_OFFSET`, `FRAMEBUFFER_SET_VSYNC`) SHOULD batch `0x00048013` inside the same property mailbox message as the target operation so concurrent display threads cannot interleave across outputs.

### 1.4 `config.txt` Behavior on Raspberry Pi 5 (BCM2712)

- `max_framebuffers=2`: enables firmware framebuffer allocation for both HDMI0 and HDMI1 when both are connected at boot (`config/pi5-usb.txt`, `config/cm5-nvme.txt`, Raspberry Pi `config.txt` documentation).
- `framebuffer_width` / `framebuffer_height`: sets the initial boot framebuffer size; at runtime the kext requests the monitor's EDID preferred resolution (up to `4096x2160`) via `SET_PHYSICAL_WH`, overriding the 1024x768 boot default.
- On Pi 5 (BCM2712), the VideoCore firmware supports 4Kp60 natively on both HDMI ports when the monitor advertises a 4Kp60 mode in EDID block 0 or CTA-861 extension block 1 (unlike Pi 4, Pi 5 does not require a `hdmi_enable_4kp60=1` core clock boost, though setting it is harmless).

### 1.5 Boundary: What Firmware Alone Cannot Do

The VideoCore property mailbox alone CANNOT:
1. Dynamically reprogram the BCM2712 HDMI TX PHY / PLL / Rate Manager at runtime to arbitrary high-bandwidth modes (e.g. switching between 1080p60, 1440p144, and 4K60 without rebooting or when a monitor was hot-plugged at a lower boot mode).
2. Negotiate HDMI 2.0 SCDC scrambling and 1/40 TMDS bit clock ratio over I2C (`0x54:0x20`) for TMDS character clocks > 340 MHz.
3. Directly program or verify BCM2712 PixelValve (`PV_HORZA/B`, `PV_VERTA/B`) and HDMI core timing/scrambler registers for hardware mode-set readback.

## 2. BCM2712 Display Hardware Physical Address Map

All physical addresses are from the official Raspberry Pi 5 device tree (`bcm2712.dtsi`, high peripheral window `0x10_0000_0000` + SoC offset) and corroborated by `malum-kext/hdmi_audio_bcm2712.cpp` and `malum-kext/vc_mailbox.cpp`.

| Block | Physical Base | Size | Notes / Citation |
|---|---|---|---|
| HVS6 (Hardware Video Scaler) | `0x107c580000` | `0x4000` | `bcm2712.dtsi` (`brcm,bcm2712-hvs`), `display_bcm2712.cpp` |
| PixelValve 0 (feeds HDMI0) | `0x107c410000` | `0x100` | `bcm2712.dtsi` (`brcm,bcm2712-pixelvalve0`) |
| PixelValve 1 (feeds HDMI1) | `0x107c411000` | `0x100` | `bcm2712.dtsi` (`brcm,bcm2712-pixelvalve1`) |
| DVP Clock Gate | `0x107c700000` | `0x100` | `hdmi_audio_bcm2712.cpp`; gate reg offset `0x08`, HDMI0=`1<<3`, HDMI1=`1<<4` |
| HDMI0 Core (`hdmi`) | `0x107c701400` | `0x300` | `bcm2712.dtsi` (`brcm,bcm2712-hdmi0`), `hdmi_audio_bcm2712.cpp` |
| HDMI0 DVP (`dvp`) | `0x107c701000` | `0x200` | `bcm2712.dtsi` (`brcm,bcm2712-hdmi0`) |
| HDMI0 TX PHY (`phy`) | `0x107c701d00` | `0x300` | `bcm2712.dtsi` (`brcm,bcm2712-hdmi0`), `hdmi_audio_bcm2712.cpp` |
| HDMI0 Rate Manager (`rm`) | `0x107c702000` | `0x80` | `bcm2712.dtsi` (`brcm,bcm2712-hdmi0`), `hdmi_audio_bcm2712.cpp` |
| HDMI0 Packet RAM (`packet`) | `0x107c703800` | `0x200` | `bcm2712.dtsi` (`brcm,bcm2712-hdmi0`), `hdmi_audio_bcm2712.cpp` |
| HDMI0 CSC (`csc`) | `0x107c700100` | `0x80` | `bcm2712.dtsi` (`brcm,bcm2712-hdmi0`) |
| HDMI0 DDC BSC I2C (`ddc0`) | `0x107d508200` | `0x58` | `bcm2712.dtsi` (`brcm,brcmstb-i2c`), `vc_mailbox.cpp` |
| HDMI1 Core (`hdmi`) | `0x107c706400` | `0x300` | `bcm2712.dtsi` (`brcm,bcm2712-hdmi1`), `hdmi_audio_bcm2712.cpp` |
| HDMI1 DVP (`dvp`) | `0x107c706000` | `0x200` | `bcm2712.dtsi` (`brcm,bcm2712-hdmi1`) |
| HDMI1 TX PHY (`phy`) | `0x107c706d00` | `0x300` | `bcm2712.dtsi` (`brcm,bcm2712-hdmi1`), `hdmi_audio_bcm2712.cpp` |
| HDMI1 Rate Manager (`rm`) | `0x107c707000` | `0x80` | `bcm2712.dtsi` (`brcm,bcm2712-hdmi1`), `hdmi_audio_bcm2712.cpp` |
| HDMI1 Packet RAM (`packet`) | `0x107c708800` | `0x200` | `bcm2712.dtsi` (`brcm,bcm2712-hdmi1`), `hdmi_audio_bcm2712.cpp` |
| HDMI1 CSC (`csc`) | `0x107c700180` | `0x80` | `bcm2712.dtsi` (`brcm,bcm2712-hdmi1`) |
| HDMI1 DDC BSC I2C (`ddc1`) | `0x107d508280` | `0x58` | `bcm2712.dtsi` (`brcm,brcmstb-i2c`), `vc_mailbox.cpp` |
| HD Audio / Shared HD (`hd`) | `0x107c720000` | `0x100` | `bcm2712.dtsi`, `hdmi_audio_bcm2712.cpp` |

## 3. HDMI 2.0, CTA-861, CVT-RB2 Timing & SCDC Facts

### 3.1 Pixel Clock & TMDS Character Rate (8 bpc RGB 4:4:4)

- For 8-bit-per-component RGB 4:4:4 (24-bit color), `tmds_char_rate_hz == pixel_clock_hz`.
- `h_total = h_active + h_fp + h_sync + h_bp`
- `v_total = v_active + v_fp + v_sync + v_bp`
- `refresh_mhz = floor((pixel_clock_hz * 1000) / (h_total * v_total))`
- BCM2712 HDMI 2.0 valid TMDS range: `[25,000,000 Hz, 600,000,000 Hz]` (25 MHz – 600 MHz; HDMI 2.0 max TMDS character rate is 600 MHz, i.e., 18 Gbps aggregate across 3 TMDS data channels).

### 3.2 HDMI 2.0 Scrambling & SCDC (HDMI 2.0 Specification §6.1.3 & §10.4)

- **Threshold**: `kHdmi20ScrambleThresholdHz = 340,000,000` Hz (340 MHz).
- Whenever `tmds_hz > 340,000,000`:
  - Scrambling MUST be enabled.
  - TMDS Bit Clock Ratio MUST be set to `1/40` (otherwise `1/10` for `<= 340 MHz`).
- **SCDC I2C Slave Address**: `0x54` (7-bit; write address byte `0xA8`, read address byte `0xA9`).
- **SCDC `TMDS_CONFIG` Register Offset**: `0x20`.
  - Bit `0` (`0x01`): `Scrambling_Enable` (`1` when `tmds_hz > 340 MHz`, `0` otherwise).
  - Bit `1` (`0x02`): `TMDS_Bit_Clock_Ratio` (`1` = 1/40 ratio when `tmds_hz > 340 MHz`, `0` = 1/10 ratio otherwise).
  - Therefore: `tmds_config_byte = (tmds_hz > 340000000u) ? 0x03u : 0x00u`.
- **SCDC `SCRAMBLER_STATUS` Register Offset**: `0x21`.
  - Bit `0` (`0x01`): `Scrambling_Status` (`1` indicates sink detected scrambled control periods).

### 3.3 Standard Reference Timings (CTA-861-G & VESA CVT-RB2)

All horizontal parameters are even (required for BCM2712 2-pixels-per-clock PixelValve mode):

| Mode | Active | HFP / HSW / HBP | HTotal | VFP / VSW / VBP | VTotal | Pixel Clock (Hz) | Refresh | > 340 MHz (HDMI 2.0)? |
|---|---|---|---|---|---|---|---|---|
| 1080p60 (CTA VIC 16) | 1920x1080 | 88 / 44 / 148 | 2200 | 4 / 5 / 36 | 1125 | `148,500,000` | 60.000 Hz | No |
| 1440p60 (CVT-RB) | 2560x1440 | 48 / 32 / 80 | 2720 | 3 / 5 / 33 | 1481 | `241,500,000` | 59.951 Hz | No |
| 1440p144 (CVT-RB2) | 2560x1440 | 48 / 32 / 80 | 2720 | 3 / 5 / 33 | 1481 | `580,000,000` | 143.980 Hz | **Yes** (SCDC `0x03`) |
| 4K30 (CTA VIC 95) | 3840x2160 | 176 / 88 / 296 | 4400 | 8 / 10 / 72 | 2250 | `297,000,000` | 30.000 Hz | No |
| 4K60 (CTA VIC 97) | 3840x2160 | 176 / 88 / 296 | 4400 | 8 / 10 / 72 | 2250 | `594,000,000` | 60.000 Hz | **Yes** (SCDC `0x03`) |

## 4. BCM2712 VC6 HDMI TX PHY / PLL & Rate Manager Equations

These hardware facts are established in `malum-kext/hdmi_audio_bcm2712.cpp` and `malum-kext/hdmi_audio_format.hpp`:

- **Reference crystal clock**: `kRefClockHz = 54,000,000` Hz (54 MHz).
- **VCO operating window**: `[8,000,000,000 Hz, 12,000,000,000 Hz]` (8.0 GHz – 12.0 GHz).
- **PLL / RM relationship**:
  - `VCO_hz = tmds_hz * 10 * vco_div`, where `vco_div` is a positive integer in `[1, 1023]` (10-bit field in `kPhyRegVco`).
  - Choosing `vco_div`: select the smallest integer `vco_div >= 1` such that `tmds_hz * 10 * vco_div >= 8,000,000,000` (and verify `<= 12,000,000,000`), i.e.:
    `vco_div = ceil(8,000,000,000 / (tmds_hz * 10))`.
    - Example 148.5 MHz (1080p60): `tmds*10 = 1.485 GHz` -> `vco_div = 6` -> `VCO = 8.910 GHz` (in `[8, 12]` GHz).
    - Example 297.0 MHz (4K30): `tmds*10 = 2.970 GHz` -> `vco_div = 3` -> `VCO = 8.910 GHz` (in `[8, 12]` GHz).
    - Example 580.0 MHz (1440p144): `tmds*10 = 5.800 GHz` -> `vco_div = 2` -> `VCO = 11.600 GHz` (in `[8, 12]` GHz).
    - Example 594.0 MHz (4K60): `tmds*10 = 5.940 GHz` -> `vco_div = 2` -> `VCO = 11.880 GHz` (in `[8, 12]` GHz).
  - **Rate Manager Offset Register (`kRmRegOffset = 0x18`)**:
    - Encodes `VCO_hz / (2 * kRefClockHz)` in unsigned 9.22 fixed-point format in bits `[30:0]`, with bit `31` (`0x80000000`) set to enable offset mode:
    - `rm_frac = ((VCO_hz << 22) + kRefClockHz) / (2 * kRefClockHz)` (note `12e9 << 22 = 5.03e16 < 2^64`, so `uint64_t` does not overflow).
    - `rm_offset_reg = 0x80000000u | static_cast<uint32_t>(rm_frac & 0x7fffffffu)`.
  - **PHY Registers** (offsets from HDMI `phy` base `0x107c701d00` / `0x107c706d00`):
    - `kPhyRegRef = 0x1c`: expected reference config `0x2036u` (54 MHz ref, mask `0x23ffu`).
    - `kPhyRegPost = 0x28`: post-divider register, low 5 bits `[4:0] = 9u` (`10 - 1` for 10-bit TMDS serialization).
    - `kPhyRegVco = 0x2c`: VCO divider register, bit `10` (`0x400u`) = enable, bits `[9:0]` = `vco_div`.
    - `kPhyRegPllCfg = 0x44`: PLL configuration register.
    - `kPhyRegWordSel = 0x54`: TMDS clock word select (`0` for 1/10 clock ratio when `<= 340 MHz`, `3` for 1/40 clock ratio when `> 340 MHz`).
  - **Rate Manager Registers** (offsets from HDMI `rm` base `0x107c702000` / `0x107c707000`):
    - `kRmRegControl = 0x00`
    - `kRmRegOffset = 0x18`
    - `kRmRegFormat = 0x1c`
  - **Round-Trip Verification**: plugging `(rm_offset_reg, vco_reg, ref_reg, post_reg)` back into the inverse equation `tmds_hz = round(((rm & 0x7fffffff) * 2 * 54000000) / ((vco & 0x3ff) * 10 * 2^22))` MUST recover the requested `tmds_hz` within `<= 2 Hz`.

## 5. PixelValve Timing Register Facts (BCM2712)

From `bcm2712.dtsi` and BCM2835/BCM2711/BCM2712 PixelValve register map facts (`PV0 = 0x107c410000`, `PV1 = 0x107c411000`):

| Offset | Register | Bit Fields |
|---|---|---|
| `0x00` | `PV_CONTROL` | Bit `0`: `EN` (enable). Bits `[3:2]`: `CLK_SELECT`. |
| `0x04` | `PV_V_CONTROL` | Bit `0`: `VIDEN` (video enable). Bit `1`: `CONTINUOUS`. Bit `4`: `INTERLACE`. |
| `0x0c` | `PV_HORZA` | Bits `[31:16]`: `HBP / ppc`. Bits `[15:0]`: `HSYNC / ppc`. |
| `0x10` | `PV_HORZB` | Bits `[31:16]`: `HFP / ppc`. Bits `[15:0]`: `HACTIVE / ppc`. |
| `0x14` | `PV_VERTA` | Bits `[31:16]`: `VBP`. Bits `[15:0]`: `VSYNC`. |
| `0x18` | `PV_VERTB` | Bits `[31:16]`: `VFP`. Bits `[15:0]`: `VACTIVE`. |

- On BCM2712 HDMI (2 pixels per clock), `ppc = 2u`.
- All four horizontal timing values (`h_active`, `h_fp`, `h_sync`, `h_bp`) MUST be non-zero, divisible by `ppc`, and `(val / ppc) <= 0xffff`.
- All four vertical timing values (`v_active`, `v_fp`, `v_sync`, `v_bp`) MUST be non-zero and `<= 0xffff`.
- Decoding (`PV_HORZA`, `PV_HORZB`, `PV_VERTA`, `PV_VERTB`) with `ppc = 2` provides hardware mode-set readback verification.

## 6. Clean-Room Implementation Contract (`malum-kext/hdmi_bcm2712_clean.hpp`)

The clean-room implementer MUST write `malum-kext/hdmi_bcm2712_clean.hpp` as a **pure freestanding C++20 header**
that compiles cleanly under:
`clang++ --target=aarch64-none-elf -std=c++20 -ffreestanding -mgeneral-regs-only -Wall -Wextra -Werror`
with zero kernel/libc/floating-point dependencies, inside `namespace ravyn::display::hdmi_clean`.

### Required Types & Functions

1. **Constants & Port Map**:
   - `kMaxPorts = 2u`, `kRefClockHz = 54000000ULL`, `kVcoMinHz = 8000000000ULL`, `kVcoMaxHz = 12000000000ULL`
   - `kTmdsMinHz = 25000000u`, `kTmdsMaxHz = 600000000u`, `kHdmi20ScrambleThresholdHz = 340000000u`
   - `kScdcI2cAddr = 0x54u`, `kScdcRegTmdsConfig = 0x20u`, `kScdcRegScramblerStatus = 0x21u`
   - `kScdcScramblingEnable = 0x01u`, `kScdcTmdsBitClockRatio40 = 0x02u`
   - `kPvPixelsPerClock = 2u`
   - `kPvRegControl = 0x00u`, `kPvRegVControl = 0x04u`, `kPvRegHorzA = 0x0cu`, `kPvRegHorzB = 0x10u`, `kPvRegVertA = 0x14u`, `kPvRegVertB = 0x18u`
   - `kPhyRegRef = 0x1cu`, `kPhyRegPost = 0x28u`, `kPhyRegVco = 0x2cu`, `kPhyRegPllCfg = 0x44u`, `kPhyRegWordSel = 0x54u`
   - `kRmRegControl = 0x00u`, `kRmRegOffset = 0x18u`, `kRmRegFormat = 0x1cu`
   - `struct PortDesc { uint32_t port; uint32_t fw_display_id; uint64_t hdmi_base; uint64_t dvp_base; uint64_t phy_base; uint64_t rm_base; uint64_t packet_base; uint64_t csc_base; uint64_t pv_base; uint64_t ddc_base; uint32_t dvp_gate_bit; };`
   - `constexpr const PortDesc *port_desc(uint32_t port) noexcept` (returns HDMI0 for 0, HDMI1 for 1, `nullptr` otherwise).
   - `constexpr int port_for_fw_display_id(uint32_t fw_display_id) noexcept` (2 -> 0, 7 -> 1, else -1).

2. **Mode Timings & HDMI 2.0 Classification**:
   - `struct ModeTiming { uint32_t h_active, h_fp, h_sync, h_bp; uint32_t v_active, v_fp, v_sync, v_bp; uint32_t pixel_clock_hz; bool h_pos_sync, v_pos_sync; };`
   - Standard preset `constexpr` timings: `kMode1080p60`, `kMode1440p60`, `kMode1440p144`, `kMode4k30`, `kMode4k60`.
   - `constexpr bool validate_timing(const ModeTiming &m) noexcept`
   - `constexpr uint32_t refresh_mhz(const ModeTiming &m) noexcept`
   - `constexpr bool needs_hdmi20_scrambling(uint32_t tmds_hz) noexcept`
   - `constexpr uint8_t scdc_tmds_config_byte(uint32_t tmds_hz) noexcept`

3. **VC6 PLL / Rate Manager Synthesizer & Readback**:
   - `struct Vc6PllConfig { uint32_t tmds_hz; uint64_t vco_hz; uint32_t vco_div; uint32_t ref_reg; uint32_t post_reg; uint32_t vco_reg; uint32_t rm_offset_reg; uint32_t word_sel_reg; bool scrambled; };`
   - `constexpr bool compute_vc6_pll(uint32_t tmds_hz, Vc6PllConfig &out) noexcept`
   - `constexpr uint32_t recover_tmds_hz(uint32_t rm_offset_reg, uint32_t vco_reg, uint32_t ref_reg, uint32_t post_reg) noexcept`

4. **PixelValve Timing Encoder / Decoder (Mode-Set Readback)**:
   - `struct PvTimingRegs { uint32_t horza; uint32_t horzb; uint32_t verta; uint32_t vertb; };`
   - `constexpr bool encode_pv_timings(const ModeTiming &m, PvTimingRegs &out, uint32_t ppc = kPvPixelsPerClock) noexcept`
   - `constexpr bool decode_pv_timings(const PvTimingRegs &regs, ModeTiming &out, uint32_t ppc = kPvPixelsPerClock) noexcept`
   - `constexpr bool verify_pv_readback(const ModeTiming &expected, const PvTimingRegs &observed, uint32_t ppc = kPvPixelsPerClock) noexcept`

5. **Dual-Display Route Planner**:
   - `enum class RouteKind : uint8_t { kNone, kFirmwareOnly, kCleanRoomHardware };`
   - `struct OutputPlan { bool present; uint32_t port; uint32_t fw_index; uint32_t fw_display_id; uint32_t width; uint32_t height; uint32_t refresh_mhz; uint32_t tmds_hz; bool hdmi20_scrambling; RouteKind route; };`
   - `struct DualDisplayPlan { uint32_t active_count; OutputPlan outputs[kMaxPorts]; };`
   - `constexpr OutputPlan plan_output(uint32_t port, uint32_t fw_index, uint32_t fw_display_id, bool fw_allocated, uint32_t fw_w, uint32_t fw_h, const ModeTiming &target) noexcept`:
     - If `fw_allocated && fw_w == target.h_active && fw_h == target.v_active`, route is `RouteKind::kFirmwareOnly`.
     - Otherwise, if `validate_timing(target)` and `compute_vc6_pll(target.pixel_clock_hz, ...)`, route is `RouteKind::kCleanRoomHardware`.
     - Otherwise `present = false, route = RouteKind::kNone`.
