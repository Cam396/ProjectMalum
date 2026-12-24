# How it works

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

The [porting guide](MACOS-27-PI5-PORTING-GUIDE.md) covers the build and the first boot.

## What is turned off

- No pointer authentication. The A76 doesn't have PAC, so every `PAC*`/`AUT*` is a `NOP` and `RETAA` and
  friends are plain `RET`/`BR`/`BLR`.
- We skip corecrypto's FIPS self-test and stub out FairPlayIOKit's start.
- SIP is off (`csr_active_config` `0x1ff7`, details in [SIP-MINIMAL.md](SIP-MINIMAL.md)). So is the
  sealed-system root hash check and the sealed-snapshot check, and we ignore the `cs_validate_page` taint
  result.
- AMFI still runs. Anything extra you want to run needs its CDHash in the boot trust cache.
- Every GPU client shares one GPU address space. Only WindowServer and root diagnostics get direct scanout
  mappings. More in [SECURITY.md](../SECURITY.md).
