# `malum-bmc` — Automated Raspberry Pi 5 Hardware Test & Netboot BMC

> Part of **Project Malum** (`https://github.com/Cam396/projectmalum`).


Turns a **Raspberry Pi Pico WH** into an automated Baseboard Management Controller (BMC) for bare-metal **Raspberry Pi 5 (`BCM2712`) macOS 27.2.1 / XNU** bring-up: live UART serial capture + panic detection, hard/soft power cycling over `J2`, 3.3V power-state sensing, dual USB + Wi-Fi control, onboard Morse status LED, and runtime `BOOTSEL` physical operator controls — paired with zero-dependency Gigabit DHCP/TFTP netboot servers and the Universal `RavynV3DMetal` plugin in [`host/`](host/).

![Raspberry Pi Pico WH to Raspberry Pi 5 BMC Wiring Diagram](wiring-diagram.png)

*(Alternative 40-pin header wiring: [wiring-diagram-40pin.png](wiring-diagram-40pin.png) · J2 pad location under Active Cooler: [j2-under-cooler-guide.png](j2-under-cooler-guide.png))*

---

## Included Host Tools (`host/`)

| File | Role |
|---|---|
| [`host/RavynV3DMetal.m`](host/RavynV3DMetal.m) | Universal `arm64+arm64e` macOS 27.2.1 `Metal.framework` plugin (`v32`, Boot 56 — 0 crashes, 0 stubs, bilinear multi-format compositor + frosted Liquid Glass). |
| [`host/pico_pi5_bmc.py`](host/pico_pi5_bmc.py) | Host-side USB & Wi-Fi CLI for power cycling, UART tailing, panic detection, and automated `boot-test` runs. |
| [`host/pi5_dhcp_server.py`](host/pi5_dhcp_server.py) | RPi-OUI-filtered RFC 2131 DHCP server for direct host↔Pi 5 Ethernet netbooting. |
| [`host/pi5_tftp_server.py`](host/pi5_tftp_server.py) | Zero-dependency RFC 1350/2348/2349/7440 Gigabit TFTP server serving `kernel_2712.img` + `config.txt` to Pi 5 EEPROM. |
| [`host/pi5_grab_screenshot.py`](host/pi5_grab_screenshot.py) / [`host/pi5_hid_send.py`](host/pi5_hid_send.py) | Framebuffer screenshot capture & UDP HID injection helpers. |
| [`host/RavynV3DVulkan.c`](host/RavynV3DVulkan.c) / [`host/pi5v3d_rcl_test.c`](host/pi5v3d_rcl_test.c) / [`host/pi5gpu.c`](host/pi5gpu.c) | Experimental VideoCore VII (`V3D 7.1.7`) Vulkan ICD, hardware RCL/CSD tests, and clock/thermal tools. |

---

## 1. Verified Hardware Wiring (Raspberry Pi Pico WH ↔ Raspberry Pi 5)

> [!CAUTION]
> **Never drive push-pull `HIGH` into Pi 5 `J2` or apply 5V to any Pico WH GPIO pin!**
> Pi 5 `J2` (next to USB-C / RTC battery) has an internal **3.3V** pull-up from the Renesas DA9091 PMIC. Always use **open-drain** (default in `config.py`: `PWR_BTN_ACTIVE_HIGH_DRIVER = False`) OR an **NPN transistor / N-MOSFET** (strongly recommended so unplugging the Pico WH never loads down `J2`!).

### Pinout Table

| Signal | Pico WH Physical Pin | Pico WH GPIO | Pi 5 Debug UART (`J14`, 3-pin JST-SH between micro-HDMI ports) — **Recommended** | Pi 5 40-Pin Header Alternative (`dtparam=uart0_console`) |
| --- | --- | --- | --- | --- |
| **UART TX** (Pico → Pi 5) | **Pin 1** | **GP0** (`UART0 TX`) | **`J14` Pin 3 (`RX`)** | **Pin 10** (`GPIO 15 / RXD0`) |
| **UART RX** (Pi 5 → Pico) | **Pin 2** | **GP1** (`UART0 RX`) | **`J14` Pin 1 (`TX`)** | **Pin 8** (`GPIO 14 / TXD0`) |
| **Common Ground** | **Pin 3** | **GND** | **`J14` Pin 2 (`GND`)** | **Pin 6** (`GND`) |
| **Pi 5 Power Button** | **Pin 4** | **GP2** (`OPEN_DRAIN`) | **`J2` Round Pad (`PWR_BTN`)** *(and `J2` Square Pad → common `GND`)* | Same `J2` pads |
| **Pi 5 3.3V Power Sense** *(optional)* | **Pin 5** | **GP3** (`IN`, `PULL_DOWN`) | **40-pin Pin 1 (`3V3_SYS`)** through a **10 kΩ series resistor** | Same |

### Recommended Transistor Isolation for `J2` (Prevents Backpowering if Pico USB Is Unplugged)

```text
Pico WH GP2 (Pin 4) ──[ 1 kΩ ]──► Base (2N2222 / BC547 NPN)
                                   Collector ──► Pi 5 J2 Round Pad (PWR_BTN)
                                   Emitter   ──► Common GND (Pico Pin 3 & Pi 5 J2 Square Pad)
```

If you wire an NPN transistor (or 2N7000 N-MOSFET), set `PWR_BTN_ACTIVE_HIGH_DRIVER = True` in `firmware/config.py`.
If direct-wired without a transistor, leave `PWR_BTN_ACTIVE_HIGH_DRIVER = False` (strict open-drain) and keep both boards powered together.

---

## 2. What Both Buttons Can Do Once Running

### Pi 5 `J2` Power Button (Controlled by Pico WH)
- **Short tap (`250 ms`) while OFF:** Powers ON / boots the Pi 5.
- **Short tap (`250 ms`) while ON:** Sends a clean power-button event to the running OS (graceful shutdown in Linux/macOS, or a custom bare-metal XNU `kdb` debug-break hook!).
- **Long hold (`5,600 ms`):** Triggers the Renesas DA9091 PMIC **hardware force power-off** — guaranteed to work even if XNU is deadlocked in EL1/EL2 with interrupts masked.
- **`power_cycle`:** Holds `J2` for `5.6s` → releases for `1.8s` → taps `250 ms` → clean cold boot!

### Pico WH `BOOTSEL` Button (Readable at Runtime via `rp2.bootsel_button()`)
- **Short tap (`< 1.2s`):** Blinks Pi 5 status in **Morse code** on the Pico LED (`ON`, `OFF`, or `PNC` if a kernel panic was detected on UART!).
- **Double tap:** Sends a soft power-button tap (`250 ms`) to Pi 5 `J2`.
- **Long hold (`>= 2.8s`):** Emergency **hard power-cycle** of the Pi 5 (blinks `RST` in Morse).

---

## 3. Flashing the Pico WH (Takes ~60 Seconds)

1. Download the official **MicroPython UF2 for Raspberry Pi Pico W** (`RPI_PICO_W-*.uf2`) from micropython.org.
2. Hold **`BOOTSEL`** on the Pico WH, plug into your Windows PC via micro-USB, and drag-and-drop the `.uf2` onto the `RPI-RP2` drive.
3. Optional: edit `firmware/config.py` if you want Wi-Fi HTTP access (`WIFI_SSID`, `WIFI_PASSWORD`, `API_TOKEN`) or NPN driver mode (`PWR_BTN_ACTIVE_HIGH_DRIVER = True`).
4. Copy the firmware files to the Pico WH using `mpremote`:
   ```powershell
   pip install mpremote pyserial
   mpremote connect COM5 fs cp firmware/config.py :config.py
   mpremote connect COM5 fs cp firmware/main.py :main.py
   mpremote connect COM5 reset
   ```

---

## 4. AI Agent & Human CLI Usage

```powershell
# Check Pi 5 power state, UART byte count, panic counter, and Wi-Fi IP
python host/pico_pi5_bmc.py --usb COM5 status

# Cold power-cycle the Pi 5 (works even if XNU is hard-hung)
python host/pico_pi5_bmc.py --usb COM5 power cycle

# Stream live Pi 5 kernel serial console
python host/pico_pi5_bmc.py --usb COM5 uart tail --follow

# Automated bare-metal build -> TFTP deploy -> hard reboot -> wait for milestone -> JSON result
python host/pico_pi5_bmc.py --usb COM5 boot-test --tftp-src kernel8.img --tftp-dst \\wsl$\Ubuntu\srv\tftp\kernel8.img --wait "RAVYN-" --stop-on-panic --log-out pi5-boot.log

# Blink a Morse message on the Pico WH LED (works over USB or Wi-Fi HTTP!)
python host/pico_pi5_bmc.py --usb COM5 morse "OK"
python host/pico_pi5_bmc.py --http http://192.168.1.50 status
```
