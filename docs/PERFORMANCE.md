# Numbers

All from an 8 GB Raspberry Pi 5 with macOS 27.2.1 (`26B131`). A few of the older rows were probably measured on a weak
power supply, which makes them low.

| What | Result |
|---|---|
| CPU | 2.4 GHz stock, 3.1 GHz sustained overclocked (`arm_freq=3100`, big cooler, fan driven by the kext) |
| Geekbench 7, 3.4 GHz, fan at full speed | [936 single-core, 2097 multi-core](https://browser.geekbench.com/v7/cpu/1140590). Only 3 % more than at 3.1 GHz. A 30 minute render with the GPU at 1.4 GHz as well switched the Pi off, so this is a setting for benchmarks. |
| Geekbench 7, stock, fan off | [728 single-core, 1777 multi-core](https://browser.geekbench.com/v7/cpu/1140693) |
| Desktop, 120 Hz monitor | up to 120 fps, best case, seen by a tester. Our own test screen stops at 60 Hz. |
| GPU blit (TFU) | 3.2 to 3.4 GB/s |
| SkyLight shaders | 33 of 33 compile through `malum-air2v3d` |
| SD card | 55 to 59 MiB/s reading files with the desktop running. The driver's own raw read test at startup gave 82 to 83 MiB/s. |
| NVMe | 90 MB/s read, 40 MB/s write at Gen 3, in mid-December, before the driver was reworked. Not measured again on a Pi yet: we have no drive, so [tell us your number](STATUS.md#nvme). |
| Ethernet | 941 Mbit/s one way, about 910 Mbit/s each way at once |
| Wi-Fi | 113 to 135 Mbit/s, WPA2 |
| Instruction traps during boot | about 1.7 million, down from about 59 million, now that corecrypto's PAC instructions are rewritten instead of emulated on every call ([details](../malum-xlate/README.md#preserving-the-userspace-corecrypto-self-test-on-26b131)) |

## Taken back

- **GPU compute, 246 and 296 GFLOPS.** That is more than the GPU can do: 16 QPUs reach 128 GFLOPS at 1.0 GHz and
  153.6 at 1.2 GHz. The test did less work than it counted.
- **3D benchmark, 226 FPS at 720p and 116 FPS at 1080p.** It timed 60 and 30 frames, a fraction of a second, with
  shaders an old version of the plug-in had built in. The plug-in no longer has them.

Both come back when a corrected test has run on a Pi. This is a frame of the 3D benchmark, drawn by the Pi's GPU at the
time:

![A magenta ring, a textured cube and two spheres](assets/malum-v3d-3d-hw.png)

## Desktop frame rate

Frames per second that WindowServer put together at 1080p, before and after its render jobs on the desktop
picture were merged. All of it is from one boot on 2026-12-21, overclocked (`malum_perf_sustain=3100/1250`), with a
diagnostics build of the Metal plug-in that switches the change on and off. Each number is one run of 8 seconds,
old and new in turn.

| Workload | Before | After |
|---|---|---|
| 200 moving Core Animation layers | 45.0, 53.4 | 58.7, 58.7, 57.2 |
| The same under a blurred view | 30.0, 29.6 | 42.6, 45.1 |
| Scrolling a long page in Safari | 45.2 | 41.4, 53.4 |
| A window redrawn with Core Graphics | 59.2, 57.6 | 55.1, 59.8 |
| Dragging a window | 26.8, 24.2 | 29.6, 29.6, 27.7 |

Core Graphics shows no gain, and scrolling varies too much between runs to say how much it gained. The first scroll
run (9.7 before the change) is left out because Safari was still starting. Dragging a window is the slowest case and
doesn't reach 60.

## Minecraft: Java Edition

26.4.1 with Sodium, Pure Metal and other performance mods, render distance 8, in a window of 854×480, on a Pi overclocked
to 3.1 GHz with the GPU at 1.2 GHz: 43 frames a second on average, 27.5 in the slowest 1 %. One run on 2026-12-22, a
flight through a fixed scene. We changed Pure Metal so that it accepts the Pi's GPU, and that version isn't published yet.
