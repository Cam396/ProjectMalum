# Wi-Fi speed

This covers the default Wi-Fi driver: `wifi_sdio_bcm2712.cpp`, `wifi_sdio_dat1.cpp`, `cyw43455_link.cpp` and
`wifi_native_boot.cpp`. None of the options below has been measured on a Pi yet, so they are all off by default.

**Target:** faster than Linux on the same Pi 5, which published tests put at about
[217 Mbit/s](https://www.tomshardware.com/news/raspberry-pi-5-wi-fi-faster) at 5 GHz.

## The SDIO link

An earlier version of this page said that 50 MHz High-Speed (200 Mbit/s on the wire) is the most the Pi 5 can do,
because the board has no 1.8 V switch. That was wrong. 217 Mbit/s of real traffic does not fit in it.

| Source | What it says |
| :--- | :--- |
| Pi 5 firmware device tree, `mmc@1100000` (C0 and D0) | `sd-uhs-ddr50`, 4 bits, no `sd-uhs-sdr50`, no `sd-uhs-sdr104`, no `vqmmc-supply` |
| CYW43455 datasheet (002-15051) | SDIO 3.0 with DDR50 at 50 MHz and SDR104 up to 208 MHz. The UHS modes use 1.8 V signalling. The I/O rail may be 1.8 to 3.3 V |

There is no voltage switch because the I/O rail is fixed. DDR50 does not need one here: the board maker declares
it for this wiring.

| Mode | On the wire | Pi 5 onboard radio |
| :--- | :--- | :--- |
| High-Speed / SDR25, 50 MHz | 200 Mbit/s | default |
| DDR50, 50 MHz, both edges | 400 Mbit/s | `malum_wifi_fast` bit 1 |
| SDR50, 100 MHz | 400 Mbit/s | not declared for this board, and no faster than DDR50 |
| SDR104, up to 208 MHz | 832 Mbit/s | the chip has it, the board does not declare it. Not attempted |

The radio's highest rate is 433.3 Mbit/s (one stream, 80 MHz, 256-QAM). 802.11 overhead usually leaves 65 to 75%
of that for TCP, so DDR50 is not expected to be the limit.

At every start the driver logs what the chip and the host report (`SDIO modes:`). With DDR50 on, it first moves
64 KiB of test data each way through the chip's RAM, then loads the firmware, which is also read back and
compared. If either fails, the link goes back to 50 MHz High-Speed. A data error later restarts the radio without
DDR50 until the next boot.

## Options

`malum_wifi_fast=<sum>` in the boot arguments. Without it, all are off.

| Value | Option | Without it |
| ---: | :--- | :--- |
| 1 | DDR50 | 50 MHz High-Speed |
| 2 | ADMA2 for transfers of 512 bytes and more | the CPU copies every word from the FIFO |
| 4 | The worker sleeps until the chip raises DAT1 or macOS queues a packet | it polls every 1 ms |
| 8 | No sleep while frames are moving, and FIFO copies without a barrier per word | 1 ms sleep after at most 16 frames |
| 16 | Block Ack receive window of 64 frames | the firmware's default, which is logged |
| 32 | 802.11 power save off | the firmware's default, which is logged |

63 turns on everything. When sending, 16 frames of 1500 bytes per pass and a sleep of at least 1 ms limit the default
to 192 Mbit/s before any transfer time, so option 8 matters even with a faster link.

Already in the driver: receive aggregation on the SDIO bus (glomming, up to 32 KiB), and no lock held while
waiting for transmit credits. Not there: transmit glomming. The frame format is not in any public document we
have, so it is not implemented.

## Radio settings that are left alone

Transmit power, country and calibration come from the board's NVRAM file and the CLM file. The driver checks that
the CLM loaded. It does not change the power limits. The 5 GHz channels that need radar detection are scanned
passively and left to the firmware. `btc_mode`, the Wi-Fi and Bluetooth coexistence setting, comes from the NVRAM
file and is logged.

## Bluetooth

The UART runs at 3 Mbaud, which is more than Bluetooth EDR's 2.1 Mbit/s. The chip accepts up to 4 Mbaud, but the
96 MHz UART clock divided by 16 gives 6, 3 or 2 Mbaud, not 4.

The driver fills the UART's whole transmit FIFO at a time and works from its interrupt (GIC SPI 276, the
`/arm-io/bt-uart` node that `malum_pack.py` adds). If the interrupt fails its test at start, or the image has no such
node, it polls. `malum_bt_irq=0` forces polling.

`ioreg -r -n BLTH -l` shows what the controller reports about itself (`MalumHci*`, `MalumLe*`: the status byte, then the
return parameters as the Bluetooth specification lists them), the UART's error counters, and the commands from macOS that
the controller refused (`MalumHciRefused`: 16-bit opcode, 16-bit status, 32-bit count, little-endian). macOS gets the
controller's own answers; only the chip number is replaced.

With the pinned firmware the controller reports LE features `0x0800003f`: data length extension, but no 2M or Coded PHY,
no extended advertising and no address resolution in the controller.

A kext built with `MALUM_BT_TEST=1` measures the UART at start: the controller loops 512 packets back, once with
interrupts and once polling. The result, in kB/s each way, is in `MalumUartTestInterrupts` and `MalumUartTestPolling`;
0 means packets were lost or changed.

## The older driver

`malum_wifi=legacy` (`sdio_bcm2712.cpp`, `wifi_bcm43455.cpp`) stays at 50 MHz High-Speed with CPU copies and
polling. It is kept for comparison only.
