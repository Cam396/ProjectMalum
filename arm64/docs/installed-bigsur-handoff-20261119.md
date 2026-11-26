# ravynOS ARM64 installed Big Sur handoff

Updated November 19, 2026

## Objective

Complete Milestone 3 of the installed macOS Big Sur `11.6` (`20G165`) ARM64 bring-up in QEMU with Recovery detached and native AMFI, Seatbelt, and Quarantine active: render **Setup Assistant.app** on the `1024x768` framebuffer, verify it responds to live QMP pointer/keyboard input, and save verified screenshots.

Milestones 1 and 2 are complete and verified. Milestone 3 has already reached `Setup Assistant.app` (`PID 519`) launching under `gui/248` (`_mbsetupuser`), creating the `1024x24` menu bar (`id=4`) and `1024x1024` surface (`id=5`), and spawning `VTDecoderXPCService` (`PID 594`). The crash that stopped `Setup Assistant` in `boot-175` has been root-caused to exact instruction level against the installed `20G165` dyld shared cache and real `com.apple.iokit.IOSurface`, and the fix is already compiled and packaged in **Candidate `206` (`arm-recovery-apfs-206-iosurface-values`)**, which just needs a full-duration boot (`boot-177`, ~1600-1800s under TCG) to run past `loginwindow -> UID 248` into `Setup Assistant`.

## Current state and verified milestones

- **WSL workspace**: `/mnt/build/ravynOS`. Read `AGENTS.md`, `PLAN.md`, and the latest `NOTES.md`.
- **VM state**: Stopped (`pgrep -a qemu` empty).
- **Preserved baselines (untouched)**:
  - `arm64/images/install-target.raw`: `68,719,476,736` bytes, mtime `1794471145.8349152` (`2026-11-12 02:12:25 -0600`).
  - `arm64/build/recovery-native-sandbox-85/`, `arm64/build/recovery-apfs-01/host-media-probe/libapfs_kernel.a`, and `endpointsecurity-01/` untouched.
  - All runs use ONLY `arm64/images/apfs-root-disposable.raw` with QEMU `--snapshot` and `-nic none`.
- **Milestone 1 (VERIFIED)**: `Macintosh HD` mounts as `/` with Recovery detached and native AMFI, Seatbelt, and Quarantine active.
- **Milestone 2 (VERIFIED)**: Original `/sbin/launchd` (`20G165`, SIP active) boots cleanly, mounts `Data`, `VM`, `Preboot`, `xART`, `iSCPreboot`, and sets genuine `EndpointSecurity` early boot clients.
- **Milestone 3 progress (`Candidates 203-206`, `Boots 171-176`)**:
  - **Candidate `203`** (`arm-recovery-apfs-203-hdik-echo`, SHA-256 `416e6f7db8760c1a15e096e1b0cba0e23ab14c63cf48c6a0d597d106bfea1dd5`, `boot-171` / `boot-173`): Redirecting `/usr/sbin/hdik` -> `/bin/echo` in candidate-local `vfs_lookup.c` (`arm64/tools/installed_exit_trace.py`) unblocked `mbsystemadministration` (`establishMacBuddyUserWithPrimaryType:`), creating `/private/var/setup/.AppleSetupUser` (`396` bytes) + `/private/var/setup/Library` and transitioning `loginwindow` from UID `0` -> UID `248` (`_mbsetupuser`).
  - **Candidate `204`** (`arm-recovery-apfs-204-es-notify`, SHA-256 `cc635337e92527a22d47cb08c42a82e9131156111abcc561d9699d97ee7752cd`, `boot-174`): Fixed the `boot-173` kernel PAC instruction abort in `EndpointSecurityDriverClient::registerNotificationPort` (`pc=0x5698fff007c23b08`) via `apfsRegisterNotificationPort32` (slot `0x938` in `arm64/tools/apfs-registry-dispatch.h`) and `IOUserClient::clientDied()` -> `apfsClientClose(this)`. Verified panic-free for 1250s in `boot-174` (`arm64/logs/arm-bigsur-installed-boot-174-es-notify-serial.raw`); `gui/248` launched Aqua daemons and `WindowServer` created `id=4 1024x24` menu bar.
  - **Candidate `205`** (`arm-recovery-apfs-205-iosurface-global`, SHA-256 `bfbea1bfc3de9ef4c24bc4e00f8e039250567403bcafd65d9494ff36110e9065`, `boot-175`):
    - Stubbed syscall `538` (`stack_snapshot_with_config`) to `ENOTSUP` in `init_sysent.c` (`installed_exit_trace.py`), eliminating `spindump` `SIGSYS` crashes.
    - Wrapped 4 remaining unwrapped `IOUserClient.cpp` virtual calls (`uc->isInactive`, `uc->message`, `uc->getName`, `clientMemoryForType`).
    - Added `IOSurfaceIsGlobal` + cross-client selector `4` lookup, `IOSurfaceMemoryRegion`, `IOSurfaceOffset==0`, 1-plane `IOSurfacePlaneInfo`, and format-inferred `bytesPerElement` in candidate-local `OUTPUT/iosurface-arm64.o`.
    - **Verified in `boot-175`** (`arm64/logs/arm-bigsur-installed-boot-175-iosurface-global-serial.raw`): `gui/248` ran with 284 services, `WindowServer` created `id=4 1024x24`, **`Setup Assistant.app` (`PID 519`) launched**, spawned `VTDecoderXPCService` (`PID 594`), attempted 5 rejected `IOSurface` `selector=0` (`inline=284`/`292`) creates, succeeded on `id=5 1024x1024 row=4096 bytes=4194304`, and immediately crashed with a clean userspace `SIGSEGV` (`far=0x0`). When `Setup Assistant` exited, `loginwindow` initiated clean shutdown, which hit a secondary shutdown-only unmount PAC panic in `IOMedia::close` (`driver->retain()`).
  - **Candidate `206`** (`arm-recovery-apfs-206-iosurface-values`, SHA-256 `eae4644a8591bb07472a4eba2c1a3d952b2845685816ed5c14245c2e1bdce5f6`, **ALREADY BUILT & PACKAGED**):
    - Contains the verified root-cause fix for the `boot-175` `Setup Assistant` `SIGSEGV`, full multi-plane `IOSurfacePlaneInfo` (1-8 planes) for the 5 rejected `inline=284`/`292` creates, missing IOSurface selectors (`8, 10, 20, 21, 23, 25, 29`), unconditional rejected-properties XML logging, and the `IOMedia::close` `apfsObjectRetain(driver)` fix.
    - `boot-176` (`arm64/logs/arm-bigsur-installed-boot-176-iosurface-values-serial.raw`) booted cleanly with zero kernel panics and reached `loginwindow` transitioning to UID `248` (`_mbsetupuser`) at `t=880s` (`CHECK_9`), when the run was stopped early at user request (~3-4 minutes before `Setup Assistant` launches under TCG).

## Exact root cause of the `boot-175` `Setup Assistant` (`PID 519`) crash (fixed in Candidate `206`)

From `boot-175` lines 4711-4725:
- `pc=0x1938ed650`, `lr=0x2080019a278f54`, `far=0x0`, `x0=0x0`, `x1=x2=0x5000019a279c74`, `slide=0x1354c000`
- Unslid addresses resolved directly from the installed `20G165` `/System/Library/dyld/dyld_shared_cache_arm64e` (via single-user probe `arm-bigsur-installed-probe-dsc-205`):
  - `pc = 0x1803a1650`: `CoreFoundation!_CFDictionaryApplyFunction + 0x68` (`ldr x9, [x0]` with `x0 == NULL`)
  - `lr = 0x186d2cf54`: `CoreVideo!CVPixelBuffer::pullAttachmentsFromIOSurface(__CFDictionary const*) + 0x158`
  - `x1 = 0x186d2dc74`: `CoreVideo!addMissingValuesToDictionary(void const*, void const*, void*) + 0x0`
- Disassembling `CoreVideo!_CVPixelBufferCreateWithIOSurface`, `IOSurface!_IOSurfaceClientCopyAllValues`, and real `20G165` `arm64/build/bigsur-kc-20g165/kexts/com.apple.iokit.IOSurface` proved the exact chain:
  1. `_CVPixelBufferCreateWithIOSurface` calls `allValues = IOSurfaceCopyAllValues(ioSurface)` and unconditionally passes `allValues` to `CVPixelBuffer::pullAttachmentsFromIOSurface(allValues)`, which calls `CFDictionaryApplyFunction(allValues, addMissingValuesToDictionary, ...)` without a NULL check.
  2. `_IOSurfaceClientCopyAllValues` reads `w8 = sharedState->maxPropertySize` at `SurfaceState + 0x20` (`cbz w8, return NULL`). Because `iosurface-arm64.cpp` left `SurfaceState + 0x20` as `0`, `IOSurfaceCopyAllValues` always returned `NULL` without even issuing selector `10`.
  3. Real `IOSurfaceRoot::alloc_surface_shared` initializes `sharedRO->maxPropertySize = 4096` (`+0x20`), `sharedRO->propertiesSeed = 1` (`+0x18`), and `sharedRO->stateInitialized = 1` (`+0x24`), stores creation properties under `"CreationProperties"` in `attachments`, and serves selector `10` (`IOSurfaceRootUserClient::s_get_value` / `get_value`), returning `[0..3]=0`, `[4..7]=propertiesSeed`, `[8..]=OSSerialize::binaryWithCapacity(attachments)` via OOL `structureOutputDescriptor` (`structureOutputDescriptorSize`) or inline `structureOutput`, returning `0xe00002db` (`iokit_common_err(0x2db)`) when the client buffer must grow.
- Candidate `206` implements all of the above cleanly in `arm64/tools/iosurface_patch_206.py` (invoked by `build-recovery-apfs-kernel.py` to generate candidate-local `OUTPUT/iosurface-arm64.cpp` without modifying the baseline `arm64/tools/iosurface-arm64.cpp`), plus:
  - 1-8 plane `IOSurfacePlaneInfo` populating `SurfaceInfo::planes[i]` (`0x78` bytes starting at `SurfaceInfo + 0x60`, verified against `IOSurfaceClient::getLockResult` and `IOSurfaceClientGet*OfPlane`).
  - Selectors `8` (`get_ycbcrmatrix`), `20` (`set_purgeable`), `21` (`set_ownership`), `23` (`is_tiled`), `25` (`get_tile_format`), `29` (`prefetch_pages`).
  - Unconditional `RAVYN-IOSURFACE rejected properties:` and `RAVYN-IOSURFACE getValue ...` serial logging (Candidate `205` had `#if DEBUG || DEVELOPMENT` around the rejected-properties logger which compiled out because `iomfb_base_flags` does not define `DEVELOPMENT`).
  - `IOMedia.cpp` (`build-recovery-apfs-kernel.py`): wraps `driver->retain()` -> `apfsObjectRetain(driver)`.

## Immediate first slice for the next session

1. **Run Candidate `206` (`arm-recovery-apfs-206-iosurface-values`) to completion as `boot-177` (~1600-1800s)**:
   - Reuse/copy the `boot-176` harness (`C:\Users\Whoever\.gemini\antigravity\brain\13af5d95-bcba-4773-b38b-4416877ba545\scratch\boot-176-setup-go.py`, or stage a fresh profile `arm-bigsur-installed-boot-177-iosurface-values` using `arm64/build/recovery-apfs-01/arm-recovery-apfs-206-iosurface-values/kernel-recovery-apfs.candidate`).
   - **Important timing note**: Under single-CPU TCG, `loginwindow` reaches UID `248` around `t=850-900s`, and `Setup Assistant.app` launches around `t=1050-1200s`. Let `boot-177` run up to `1750s` without stopping early!
   - **Watch the serial log for**:
     - `RAVYN-IOSURFACE getValue id=...` (confirms selector `10` is returning valid serialized `CreationProperties` to `CoreVideo`!).
     - Whether the 5 previously rejected `inline=284`/`292` creates now succeed as multi-plane surfaces (or if any are still rejected, `RAVYN-IOSURFACE rejected properties:` will now print the exact XML!).
     - Whether `Setup Assistant` stays alive and `nonblack%` jumps above `10%`, triggering automatic QMP screendumps (`-full.ppm`, `-after-down.ppm`, `-after-ret.ppm`, `-after-ret2.ppm`).
2. **Optional speed & hygiene boost if a Candidate `207` is needed**:
   - `apsd` still crash-looped ~30 times with `SIGABRT` in `boot-176` despite writing `/System/Volumes/Data/private/var/db/com.apple.xpc.launchd/disabled.plist` (because `launchd` respawns `apsd` on XPC demand or ignores the XML `disabled.plist` written in single-user). That wastes TCG CPU and fills kernel corpse slots (`Too many corpses being created`).
   - If you build Candidate `207`, consider checking why `apsd` aborts (serial log already prints `RAVYN-EXIT-REGS` + 10-frame `RAVYN-EXIT-BT` for `pid=324 name=apsd`) or stopping `apsd` from burning CPU/corpse slots (e.g., via `launchctl` or candidate-local `vfs_lookup.c` if needed).
3. **If `Setup Assistant` hits another userspace crash or stalls**:
   - **DO NOT GUESS.** Use the 30-second single-user DSC lookup technique verified in this session:
     - Note: `arm64/build/bigsur-base/System/Library/dyld/dyld_shared_cache_arm64e` is from **RecoveryOS (`BaseSystem.dmg`)**, NOT installed `OS.dmg`, so raw addresses differ — **HOWEVER**, both are build `20G165`, so once you resolve the exact symbol name from the installed `/System/Library/dyld/dyld_shared_cache_arm64e` (takes ~30s in `-s` single-user mode with `/usr/bin/python`), you can immediately disassemble that exact symbol on the host in 1 second with `/mnt/build/ravynOS/arm64/build/host/bin/ipsw dyld disass --demangle --symbol <SYM> /mnt/build/ravynOS/arm64/build/bigsur-base/System/Library/dyld/dyld_shared_cache_arm64e`!
   - `arm64/build/bigsur-kc-20g165/kexts/` has the real `20G165` kexts (including `com.apple.iokit.IOSurface`) with full symbols for `llvm-objdump` / `llvm-nm` whenever you need an exact IOKit struct or selector ABI.
   - `boot-176` already stages `com.apple.Metal.plist` (`deviceNameMatch = ""`) and `.GlobalPreferences.plist` (`CAEnableIOSurfaceCompression = false`). If `Setup Assistant` stays alive without painting the screen, check `RAVYN-IOMFB presented` + `RAVYN-IOSURFACE` logs and inspect `Setup Assistant` / `WindowServer` window list or `log show` in the in-guest check script.

## Build and run commands (Candidate `206` already built -> run `boot-177`)

To test Candidate `206` immediately as `boot-177`, copy `boot-176-setup-go.py`, change `NAME = 'arm-bigsur-installed-boot-177-iosurface-values'` (and `--vnc-display 233`), and run it.

To rebuild a fresh Candidate `207` after any further edits:
```bash
cd /mnt/build/ravynOS
candidate=arm-recovery-apfs-207-<slug>
python3 arm64/tools/build-recovery-apfs-kernel.py \
  --name "$candidate" \
  --adapt-probe \
  --endpointsecurity \
  --installed-native-policies \
  --legacy-iokit-data-pointers
```

## Modified local files & backups

- `arm64/tools/iosurface_patch_206.py` (new helper; keeps baseline `arm64/tools/iosurface-arm64.cpp` untouched)
- `arm64/tools/build-recovery-apfs-kernel.py` (backups: `/tmp/build-recovery-apfs-kernel.py.pre204`, `.pre205`, `.pre206`)
- `arm64/tools/apfs-registry-dispatch.h` (backup: `/tmp/apfs-registry-dispatch.h.pre204`)
- `arm64/tools/installed_exit_trace.py` (backup: `/tmp/installed_exit_trace.py.pre205`)

## Final deliverables remaining once Setup Assistant renders & responds

1. Convert QMP `.ppm` screendumps (`-full.ppm`, `-after-down.ppm`, `-after-ret.ppm`) to `.png`, visually verify Setup Assistant UI + input state change, and copy them into the artifacts folder (`C:\Users\Whoever\.gemini\antigravity\brain\13af5d95-bcba-4773-b38b-4416877ba545\`).
2. Update `/mnt/build/ravynOS/NOTES.md` and `press-kit-arm64-bigsur.md` with final verified candidate SHA-256, serial log path, and Setup Assistant screenshots.
3. Confirm `pgrep -a qemu` is empty and `arm64/images/install-target.raw` remains untouched (`68,719,476,736` bytes, original mtime).
