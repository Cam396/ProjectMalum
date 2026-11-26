# ravynOS ARM64 installed Big Sur handoff

Updated November 18, 2026

## Objective

Continue the installed Big Sur 11.6 / 20G165 ARM64 boot in QEMU with Recovery detached. The immediate job is to fix the APFS filename-hash callback at the ARM64e-to-ARM64 boundary. Then demonstrate the installed System volume as root, original launchd running with the native policies enabled, and finally a rendered, interactive Setup Assistant.

## Where to start

- WSL workspace is `/mnt/build/ravynOS`. Read `AGENTS.md`, `PLAN.md`, and the latest `NOTES.md`. The lab tree and `src/ravynos` have existing local edits. Review the diffs and work on top of them.
- **Known-good control** is boot 93, candidate `arm-recovery-apfs-149-es-regression`. With Recovery detached it mounted Macintosh HD, passed Apple userspace FIPS, set genuine EndpointSecurity early boot clients, and logged `Early boot complete. Continuing system boot.` Native AMFI, Seatbelt, and Quarantine are enabled in a separate experimental configuration. Boot 93 is the control for the installed disk and userspace.
- **Latest native-policy attempt** is boot 108, candidate `arm-recovery-apfs-164-native-plane-property`. Original AMFI, Seatbelt, and Quarantine register. APFS finds the installed System volume, UUID `775BE98B-E993-49A8-980D-53B71E87ED65`, and enters `handle_mount`. The attempted root mount panics before launchd.
- In boot 108 the PC is `0xc6b27ff007b5df7c`, which resolves to APFS `_drec_hash_func` at `0xfffffff007b5df7c`. LR `0xfffffff007bcc330` is `_utf8_normalizeOptCaseFoldAndHash+0x320`, and the next frame returns to APFS at `0xfffffff007b5d474`. The source-built helper receives a signed callback and attempts an ordinary indirect branch. The callback fix is still open.
- The VM is stopped. The preserved `arm64/images/install-target.raw` retains size 68,719,476,736 bytes and mtime `2026-11-12 02:12:25.834915152 -0600`.

## First slice

1. Boot 108's `_fs_lookup_name_with_parent_id` loads `_drec_hash_func` into `x16`, loads `0xc231` into `x17`, signs with key IA via `pacia x16, x17` at `0xfffffff007b5d45c`, and moves the result into the fourth argument (`x3`). The call is at `0xfffffff007b5d470`. Audit the other callers of the import before applying one shared adapter.
2. Route APFS's import of `_utf8_normalizeOptCaseFoldAndHash` through a typed adapter using the existing `build-native-apfs.py` and `build-apfs-bridge.py` tools. Reuse `provider-callback-pac.h` when the observed key and modifier match its contract. Preserve the XNU helper's signature from `src/apple-xnu-8020.140.41-reference/bsd/sys/unicode.h`, authenticate and validate the callback before invoking it, and preserve the real filename hash and error behavior.
3. Use a fresh candidate name and a fresh QEMU run. Verify that the original APFS callback completes and that the prior instruction abort is absent. Capture the first later failure if the System mount or launchd still fails.

## Build and run

Run from `/mnt/build/ravynOS`. Replace the candidate and run names on each attempt.

```bash
candidate=arm-recovery-apfs-165-native-unicode-hash
run=arm-bigsur-installed-boot-109-native-unicode-hash

python3 arm64/tools/build-native-apfs.py --adapt-probe
python3 arm64/tools/build-apfs-bridge.py --adapt-probe
python3 arm64/tools/build-recovery-apfs-kernel.py \
  --adapt-probe --endpointsecurity --installed-native-policies \
  --legacy-iokit-data-pointers --name "$candidate"
python3 arm64/tools/stage-installed-apfs-profile.py \
  --name "$run" \
  --kernel "arm64/build/recovery-apfs-01/$candidate/kernel-recovery-apfs.candidate" \
  --embedded-main-disk --extension-manager-legacy --native-installed-policies
python3 arm64/tools/run-arm-graphics-console.py \
  --name "$run" --profile "arm64/images/$run" \
  --disk arm64/images/apfs-root-disposable.raw --snapshot --seconds 120 --vnc-display 203
```

Run each command only after the previous one succeeds. Keep one heavy build or test VM running at a time. Use the disposable disk in snapshot mode with the network adapter absent. Keep the original disk, known-good profiles, and existing policy checks intact. Save source diffs and serial evidence locally.

## Acceptance after this slice

- First milestone is the installed System volume mounted as `/` and original launchd starting with Recovery detached and the native policies active. Verify the actual root device and build version because BSD disk numbers can vary between boots.
- Then verify normal Data-volume setup, EndpointSecurity early clients, and the service path through `kernelmanagerd` and WindowServer. In the older diagnostic boot 45, the correct root-owned cache directories moved `kernelmanagerd` past its cache-directory failure to a missing-policy error. The native-policy profile still needs its own clean test.
- For Setup Assistant acceptance, save a real framebuffer capture and show that input advances the original UI. The current ARM64 QEMU profile uses an experimental mixed kernel data-pointer ABI. Full policy enforcement and physical Raspberry Pi support remain open.

## Evidence and code

- `arm64/logs/arm-bigsur-installed-boot-108-native-plane-property-serial.raw` (panic at line 1071)
- `arm64/build/recovery-apfs-01/arm-recovery-apfs-164-native-plane-property/kernel-recovery-apfs.candidate`
- `arm64/logs/arm-bigsur-installed-boot-93-es-regression-serial.raw`
- `arm64/docs/endpointsecurity-installed-boot-20261117.md`
- `arm64/tools/provider-callback-pac.h`
- `arm64/tools/installed-console-diagnostic.py` for an existing snapshot-only userspace diagnostic if needed later

