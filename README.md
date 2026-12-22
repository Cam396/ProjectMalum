# Project Malum

Malum runs the real Apple silicon build of macOS 27.2.1 (`26B131`) on a Raspberry Pi 5, bare metal, with no
host OS or VM software. XNU and macOS userspace run straight on the Pi's four Cortex-A76 cores at EL1/EL0, and
our drivers handle the BCM2712 and RP1 hardware.

You get the desktop over HDMI with a USB keyboard and mouse, Ethernet, and a Metal driver for the VideoCore VII
GPU. Xcode runs, and so does the iOS Simulator. Plenty is still broken (list below). Read the
[security section](#security) before putting it on anything you care about.

[Roadmap](ROADMAP.md) · [Porting guide](docs/MACOS-27-PI5-PORTING-GUIDE.md) · [Pectin](https://github.com/Cosmo/pectin) (Cosmo's experiments repo) · [Sponsor](https://github.com/sponsors/Cam396)

![Xcode and the iOS Simulator running an iPhone app, next to About This Mac showing a Raspberry Pi 5 with a BCM2712](docs/assets/malum-xcode-ios-sim.webp)

Xcode on the Pi, with a SwiftUI app running on a simulated iPhone 18 Pro Max (iOS 27.3). The glass panels in
the app are drawn by the Pi's GPU through our Metal driver.

> [!IMPORTANT]
> Use a real Pi 5 power supply (the official 27 W USB-C one or better). On a weak supply, such as a PC's USB
> port, the firmware holds the CPU at 1.0 GHz and the GPU at about half speed, and everything crawls.

## What works

- Boot to the macOS desktop over HDMI, 1080p at 60 Hz from the monitor's EDID.
- USB keyboard, mouse, hubs and storage through our RP1 xHCI driver. Apple's own USB stack is opt-in:
  `malum_usb=apple` runs it on RP1 MSI-X interrupts (ported from Pectin, where Cosmo runs USB drives and boots
  through it) and `malum_usb=apple-poll` on the older polled path. On Malum only the polled path has been
  tested, with a keyboard and mouse. Details in [docs/APPLE-USB-STACK.md](docs/APPLE-USB-STACK.md).
- HDMI TVs that overscan: System Settings > Displays has an Underscan slider, and `malum_underscan` sets it
  at boot. See [docs/OVERSCAN.md](docs/OVERSCAN.md).
- Gigabit Ethernet as `en0`.
- SD card and NVMe (PCIe Gen 1 to 3) as the system disk.
- Metal on the GPU: WindowServer composites on the V3D and the 3D benchmark below runs on it. Other Metal
  apps are hit and miss.
- Real-time clock, fan control, the power button (hold it about 2.5 s for the shut-down dialog), and thermal
  sensors.
- Less tested: Wi-Fi in the macOS Wi-Fi menu, and Bluetooth. Both are on by default once the kernel carries their
  firmware, which the installer downloads from Raspberry Pi's repositories.
- Xcode and the iOS Simulator (iOS 27.3). A simulated iPhone boots and runs apps, including Settings and
  SwiftUI apps with Liquid Glass. It's slow, and it needs a lot of the simulated device's daemons turned off.
- Experimental: Intel (x86_64) apps through Rosetta 2, on one CPU and 8 to 80 times slower than native. You supply
  Apple's Rosetta runtime, and some x86 floating-point code gives wrong results. See [docs/ROSETTA.md](docs/ROSETTA.md).

![macOS 27.2.1 desktop on a Raspberry Pi 5](docs/assets/pi5-macos27-desktop.png)

### iOS Simulator

<img src="docs/assets/malum-ios-sim-settings.webp" alt="iOS Settings in the Simulator on the Pi" width="300" align="right">

The Simulator's iPhone runs on the same GPU path as the desktop: its Core Animation and RenderBox shaders go
through `malum-air2v3d` like WindowServer's do. The glass, the blur and the search field in Settings all draw
correctly now. Until `fba74e9`, every `read()` in the Simulator's shaders returned the texture's first pixel,
because its frameworks call it without a read sampler and the compiler took the wrong operand as the
coordinate.

Below, About This Mac on the Pi next to Settings › About on the simulated iPhone.

<br clear="right">

![About This Mac showing a Raspberry Pi 5, next to iOS Settings › About in the Simulator](docs/assets/malum-about-mac-ios.webp)

## Known problems

- Sound is off by default. HDMI audio is back as a clean-room rewrite, but it's opt-in (`malum_hdmi_audio=1`)
  until it's been tested on more TVs. Without an output device, videos with sound in Safari (YouTube
  included) won't play; the [null output device](malum-audio/README.md#null-output-device) gives them one
  that discards the audio.
- In Safari, some icons and button backgrounds are missing (YouTube's player controls, for example). macOS
  doesn't let Safari's graphics process load our Metal plug-in from where it's installed, so pages draw without
  the GPU.
- An "XProtect is damaged" alert shows up on the desktop. You can dismiss it.
- The first boot after setup is slow on an SD card while Spotlight indexes and caches get built. Later boots are
  much faster. `sudo mdutil -a -i off` helps.
- On a system set up by hand, Setup Assistant can keep relaunching over a black screen.
  [Issue #1](https://github.com/Cam396/ProjectMalum/issues/1) has the fix that worked; images built with an
  account already include it.
- Don't install macOS updates or Rapid Security Responses. They'd replace the kernel and system files Malum boots
  with, so new images don't fetch them automatically; those fixes come with a new Malum image. XProtect and
  Gatekeeper data still update by themselves.
- Don't expect copy-protected (FairPlay) streaming video to play. The macOS service behind it, `lskdd`, quits
  right after every start on a Pi, so new images turn it off.
  [Details](docs/DAEMON-DIET.md#lskdd-and-protected-video), and how to do the same on a running install.
- The App Store and Apple ID sign-in are untested and probably won't work.

## How it works

The kernel expects Apple hardware: pointer authentication, the AIC interrupt controller, Apple's timers and a
pile of custom system registers. The Cortex-A76 has none of that.

- `malum-xlate` rewrites the stock kernelcache ahead of time. PAC instructions become plain ones, and the
  AIC/timer/UART code gets pointed at the Pi's GIC-400, ARM generic timers and PL011. A small EL2 stub
  (about 8 KiB) handles PSCI calls and a few system registers. The kernel takes its interrupts from the GIC
  itself; EL2 only passes them on if a core fails the delivery check at boot. Stage-2 stays off (`HCR_EL2.VM = 0`).
- `malum-kext` is a kernel extension with drivers for the SD controller, NVMe, Ethernet, USB, HDMI, the
  VideoCore mailbox, the clock, the fan and the GPU. It's freestanding C++20 built with `-Werror`.
- `malum-metal` is a Metal driver plug-in for the V3D GPU, and `malum-air2v3d` compiles Apple's AIR shader
  bitcode to V3D code through Mesa's NIR.

## Numbers

8 GB Pi 5. A few of the older rows were probably measured on a weak power supply, which makes them low.

| What | Result |
|---|---|
| CPU | 2.4 GHz stock, 3.1 GHz sustained overclocked (`arm_freq=3100`, big cooler, fan driven by the kext) |
| GPU compute | 246 GFLOPS FP32 at 1.0 GHz, 296 GFLOPS at 1.2 GHz (boot self-test) |
| GPU blit (TFU) | 3.2 to 3.4 GB/s |
| 3D benchmark | 226 FPS at 720p, 116 FPS at 1080p |
| SkyLight shaders | 33 of 33 compile through `malum-air2v3d` |
| SD card | 82 to 83 MiB/s reads |
| NVMe | 90 MB/s read, 40 MB/s write at Gen 3 (slow, being worked on) |
| Ethernet | 920 Mbps receive, 865 Mbps transmit |
| Instruction traps during boot | about 1.7 million, down from about 59 million, now that corecrypto's PAC instructions are rewritten instead of emulated on every call ([details](malum-xlate/README.md#preserving-the-userspace-corecrypto-self-test-on-26b131)) |

![The Metal 3D benchmark running on the Pi's V3D GPU](docs/assets/malum-v3d-3d-hw.png)

That's `malum_v3d_3d_game.m`. Every frame is deterministic, so you can reproduce this one exactly.

### Desktop frame rate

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

## Getting started

You need an Apple silicon Mac to build the image, a Pi 5 with a proper power supply, and your own copy of the
macOS 27.2.1 (`26B131`) IPSW. Nothing from Apple is in this repo. The
[porting guide](docs/MACOS-27-PI5-PORTING-GUIDE.md) covers the build and the first boot.

On the Mac, `./malum-install` downloads and checks the IPSW, builds the disk and writes it to an image file or
a drive. It needs a kernel and armstub you built on Linux first. [docs/INSTALL.md](docs/INSTALL.md) walks
through both.

To run the host checks on Linux (needs the [toolchain](CONTRIBUTING.md)):

```bash
./scripts/check.sh
```

The Metal checks need a Mac ([malum-metal](malum-metal/README.md#verification)).

## Repository

| Directory | Contents |
|---|---|
| [`malum-xlate/`](malum-xlate/README.md) | Kernelcache translator, EL2 stub, trust cache and `kernel_2712.img` packer. Needs the [24 MHz firmware](malum-xlate/README.md#pi-5-system-counter). |
| [`malum-kext/`](malum-kext/README.md) | Pi 5 kernel drivers and the boot arguments they take |
| [`malum-metal/`](malum-metal/README.md) | Metal driver plug-in and the 3D benchmark |
| [`malum-air2v3d/`](malum-air2v3d/README.md) | AIR to V3D shader compiler |
| [`malum-audio/`](malum-audio/README.md) | Null CoreAudio output device for apps that need one |
| [`malum-bmc/`](malum-bmc/README.md) | Pico-based power cycling, UART console and netboot rig for testing |
| [`scripts/`](scripts/check.sh), [`tests/`](tests/) | Host checks and unit tests |
| [`docs/`](docs/) | Install guide, porting guide, translation notes, research archive |

## Security

Getting this kernel to run on hardware it wasn't built for means turning a lot of protections off:

- No pointer authentication. The A76 doesn't have PAC, so every `PAC*`/`AUT*` is a `NOP` and `RETAA` and
  friends are plain `RET`/`BR`/`BLR`.
- We skip corecrypto's FIPS self-test and stub out FairPlayIOKit's start.
- SIP is off (`csr_active_config` `0x1ff7`, details in [docs/SIP-MINIMAL.md](docs/SIP-MINIMAL.md)). So is the
  sealed-system root hash check and the sealed-snapshot check, and we ignore the `cs_validate_page` taint
  result.
- AMFI still runs. Anything extra you want to run needs its CDHash in the boot trust cache.
- Every GPU client shares one GPU address space. Only WindowServer and root diagnostics get direct scanout
  mappings. More in [SECURITY.md](SECURITY.md).

Run it on a Pi that has nothing on it you need to protect.

## Legal

The repo contains no Apple binaries, IPSWs, kernelcaches, frameworks or cryptexes. You supply your own
macOS 27.2.1 IPSW. The drivers, Metal runtime, translator and shader compiler were written for this project.
Mesa's V3D compiler and packet headers are used under their MIT license; see
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

## Credits

Malum started as a ravynOS bring-up lab. *Malum* is Latin for apple.

Cosmo's [Pectin](https://github.com/Cosmo/pectin) is where a lot of the newer driver work started, and it's
ported here with Cosmo's permission. Bluetooth, the native Wi-Fi menu and the 40-pin header
drivers all came from there, along with CM5 and Pi 500+ support, the CPU frequency governor and most of the
sensor work.

Thanks to everyone who's sent PRs or tested on their own boards. The full list is on the
[contributors page](https://github.com/Cam396/ProjectMalum/graphs/contributors).

## Supporting Malum

Sponsorships pay for test hardware: [github.com/sponsors/Cam396](https://github.com/sponsors/Cam396). Test
reports from your own Pi help just as much.

## License

See [LICENSE](LICENSE) and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
