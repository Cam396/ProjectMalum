# Pectin integration, round 2

Round 1 (#20) brought over the sensors, sysinfo, storage, PMIC rails and the opt-in Wi-Fi, Bluetooth, HDMI audio, header and display bits from [Pectin](https://github.com/Cosmo/pectin) by Cosmo. This branch tracks the next round. Each item lands as its own commit(s) here, gets benched on the Pi, and the box gets ticked when it's on hardware, not before.

Same rules as round 1:
- Only Cosmo's original code or code that started in Malum. Ported files keep his header, commits carry `From Pectin by Cosmo (github.com/Cosmo/pectin), used with permission.` and a `Co-authored-by` for him.
- No GPL code in the kext, no Apple code, binaries or extracted data (compiled AIR blobs, captured shader constants, function-start tables).
- Facts like register offsets are fine; copied expression isn't. Anything borderline gets rewritten from the spec or the hardware.

## 1. Kext layout (unblocks everything else)

The kext RX slot is full (about 3 KB left after round 1). Pectin keeps `.rodata` out of RX and puts it in its own read-only region in the dead FairPlayIOKit cipher area (`0xfffffe0008d00000`, 508 KiB), and picks `-Oz` / `-Os` / `-O2` per file instead of one flag for everything.

- [ ] RO region in `build_malum_kext.py` + linker script, with overflow checks and a host test
- [ ] per-file optimisation policy (block I/O and Ethernet stay `-O2`)
- [ ] Pi bench: desktop soak, opt-in boot, SD and Ethernet within 5% of main, UDF image still mounts

## 2. GPU and Metal

Pectin has a GPU-accelerated desktop, Metal compute/render and Safari working. Its user-space V3D driver (`graphics/v3d`), Metal plug-in (`graphics/metal`), AIR to NIR compiler sources (`graphics/compiler`, not the compiled `mfcs_*_air.h` headers) and kernel V3D service (`drivers/gpu`) are original or Malum-derived.

- [ ] map Pectin's GPU stack against `malum-metal` / `malum_gpud` and the open GPU PRs, file by file
- [ ] pick what comes over and what stays, written up before any code moves
- [ ] port, keeping the gpud path working the whole time
- [ ] the compositor shader work stays out unless it gets a clean-room rewrite

## 3. Displays

Pectin does dual HDMI, 4K60 and 1440p144. Its HDMI PHY/PLL path is derived from Linux vc4 (GPL), so it can't come over as is.

- [ ] what's possible through the firmware mailbox alone (second output, higher modes)
- [ ] whatever is left gets a clean-room spec first, then an implementation from the spec

## 4. Kernel runtime

- [ ] AES acceleration (`kernel/runtime/aes_accel.*`)
- [ ] NVRAM store (`kernel/runtime/nvstore_ean.*`)
- [ ] root disk search (`kernel/runtime/root_search.cpp`)

## 5. Waiting on Cosmo's licensing changes

- [ ] HEVC decode (BSD-3 HM tables are fine; the register order learned from Linux `rpivid` needs a rewrite)
- [ ] CSI-2 camera (Linux material is being replaced upstream; the UVC bridge is original)

These get re-audited against his pushed tree before anything is ported.

## 6. Wi-Fi join from the menu

`malum_wifi=native` brings the chip up and scans, but `CWWiFiClient.interface` is nil from userspace, so there's no join from the menu yet. Pectin joins WPA2 and WPA3 networks.

- [ ] find what's missing between our native bring-up and a working join
- [ ] bench a real WPA2 join
