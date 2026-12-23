<h1 align="center">
  <a href="docs/assets/logo/malum-light.svg#gh-light-mode-only"><img src="docs/assets/logo/malum-light.svg" alt="Malum" width="440"></a>
  <a href="docs/assets/logo/malum-dark.svg#gh-dark-mode-only"><img src="docs/assets/logo/malum-dark.svg" alt="Malum" width="440"></a>
</h1>

<p align="center"><strong>macOS running directly on a Raspberry Pi 5, with hardware-accelerated Metal graphics.</strong></p>

<p align="center">
  <a href="https://github.com/Cam396/ProjectMalum/actions"><img src="https://github.com/Cam396/ProjectMalum/actions/workflows/ci.yml/badge.svg" alt="CI"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-MIT-3F9B4F" alt="MIT license"></a>
</p>

![Xcode and the iOS Simulator running an iPhone app, next to About This Mac showing a Raspberry Pi 5 with a BCM2712](docs/assets/malum-xcode-ios-sim.webp)

That's Xcode on a Pi, running a SwiftUI app on a simulated iPhone 18 Pro Max. The glass in the app is drawn by the
Pi's own GPU through a Metal driver we wrote for it.

Malum takes the Apple silicon build of macOS 27.2.1 (`26B131`), translates its kernel for the Pi's processor and
adds the drivers Apple never made: display, GPU, Ethernet, Wi-Fi, USB, storage, fan and clock. macOS then runs
straight on the board.

**[Install it](docs/INSTALL.md)** · [What works](#what-works) · [How it works](#how-it-works) · [Roadmap](ROADMAP.md) · [Sponsor](https://github.com/sponsors/Cam396) · [Pectin](https://github.com/Cosmo/pectin) (sister project)

## What works

Measured on an 8 GB Raspberry Pi 5 with macOS 27.2.1. Speeds are from an overclocked board (3.1 GHz) unless the row
says otherwise. Read [Security](#security) before you put anything you care about on it.

### Desktop and apps

| Feature | Status | Notes |
|---|---|---|
| macOS desktop | Works | 1080p at 60 Hz over HDMI, drawn by the GPU. Dragging windows can still stutter. |
| Xcode | Works | Builds and runs SwiftUI apps. |
| iOS Simulator | Works, slowly | iOS 27.3 with Liquid Glass. Many of the simulated phone's background services have to be off. |
| Metal apps | Partly | Our 3D benchmark runs at 116 FPS in 1080p. Other apps are hit and miss. |
| Safari | Partly | Pages, JavaScript and video work. Some icons and button backgrounds are missing, because Safari can't load our GPU driver yet. |
| Intel apps (Rosetta 2) | Experimental | You supply Apple's Rosetta. 8 to 80 times slower than native, and some calculations come out wrong. [Details](docs/ROSETTA.md) |
| Two displays | Partly | Each gets its own desktop. The faster drawing path is off until it's tested with two monitors. |
| TVs that cut off the edges | Works | Underscan slider in System Settings. [Details](docs/OVERSCAN.md) |
| HDMI sound | Off by default | Turn it on with `malum_hdmi_audio=1`. Without a sound device, YouTube videos won't play. |
| Hardware video decoding (HEVC) | Not yet | |
| Protected streaming, Apple Music | Doesn't work | They need Apple's security chip. |
| App Store, Apple ID | Untested | Probably won't work. |

### Network and storage

| Feature | Status | Notes |
|---|---|---|
| Ethernet | Works | 941 Mbit/s one way, about 910 Mbit/s each way at once. |
| Wi-Fi | Works | WPA2 from the normal Wi-Fi menu, 113 to 135 Mbit/s. WPA3 is built but not tested yet. |
| Bluetooth | Partly | Starts and shows up in macOS. Mice and headsets need more testing. |
| USB | Works | Keyboards, mice, hubs and drives. |
| SD card | Works | As the system disk. 55 to 59 MiB/s sequential reads. |
| NVMe | Works, slowly | As the system disk. 90 MB/s read and 40 MB/s write so far. |

### Raspberry Pi hardware

| Feature | Status | Notes |
|---|---|---|
| Fan, temperature, clock | Works | Fan speed follows the chip's temperature. |
| Power button, restart, shut down | Works | Hold the button about 2.5 s for the dialog. |
| 40-pin header | Opt-in | GPIO, I²C, SPI and serial with `malum_header=1`. |
| Camera | Not yet | |
| Sleep | Not yet | |

> [!IMPORTANT]
> Use the official 27 W USB-C supply or better. On a weak one the firmware holds the processor at 1.0 GHz and
> everything crawls.

## Support Malum

If your Pi boots with one NVMe adapter and hangs with another, I want both on my desk.
[Sponsoring Malum](https://github.com/sponsors/Cam396) buys the hardware I need to reproduce bugs and test fixes.

Test reports help just as much. The most useful one right now is HDMI sound: turn it on, then
[open an issue](https://github.com/Cam396/ProjectMalum/issues/new) with your TV or monitor model, the Malum commit, and
whether the sound was clean, choppy or missing.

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
- Music shows an "unknown error (-42408)" when it first starts, and protected songs don't play. New images turn off
  `fairplayd`, which Music would otherwise wait for forever without opening a window.
  [Details](docs/DAEMON-DIET.md#fairplayd-and-music), and the command for an existing drive.
- While nobody is signed in, `audiomxd` and `configd` can keep more than one CPU core busy at the login window, and
  the CPU at full clock. Sign in, then use **Apple menu → Lock Screen** (Control-Command-Q) instead of logging out.
  After a restart, signing in (or an image built with `--auto-login`) ends it. Measured on Pectin, not yet on Malum
  ([Pectin issue #21](https://github.com/Cosmo/pectin/issues/21), found by geerlingguy).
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
| SD card | 55 to 59 MiB/s reading files with the desktop running. The driver's own raw read test at startup gave 82 to 83 MiB/s. |
| NVMe | 90 MB/s read, 40 MB/s write at Gen 3 (slow, being worked on) |
| Ethernet | 941 Mbit/s one way, about 910 Mbit/s each way at once |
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

## Malum and Pectin

*Malum* is Latin for apple. Pectin is what you find inside one.

Three people, two projects, one goal: macOS running directly on a Raspberry Pi.

[Cam396](https://github.com/Cam396) started [Project Malum](https://github.com/Cam396/ProjectMalum), [Cosmo](https://github.com/Cosmo) started [Pectin](https://github.com/Cosmo/pectin), and [Jeff Geerling](https://github.com/geerlingguy) helps build both. Jeff brings deep Raspberry Pi knowledge, plenty of hardware and the crazy experiments, like [an AMD graphics card on a Pi](https://github.com/Cosmo/pectin/issues/13).

We’ve been in touch almost from the start. We share code, ideas and test results, and what works in one project often ends up in the other.

**Which one should I pick?** Both give you the real macOS desktop, and both aim to make it feel like Apple built it for the Pi. Malum gives you more options to tune it your way. Pectin keeps it simple, with defaults picked for you. Each runs from its own drive, so you can try both.

**Why not a single repo?** With two, we can try different ideas at the same time and keep what works best.

## Credits

Malum started as a ravynOS bring-up lab.

With Cosmo's permission, Bluetooth, the Wi-Fi menu, the 40-pin header, CM5 and Pi 500+ support and most of the sensor
work came from [Pectin](https://github.com/Cosmo/pectin). Pectin
[builds on Malum's work](https://github.com/Cosmo/pectin/blob/main/ACKNOWLEDGMENTS.md) in turn.

Thanks to everyone who has sent PRs or tested on their own boards. The full list is on the
[contributors page](https://github.com/Cam396/ProjectMalum/graphs/contributors).

## License

See [LICENSE](LICENSE) and [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
