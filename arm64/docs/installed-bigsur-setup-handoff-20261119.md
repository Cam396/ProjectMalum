# Installed Big Sur ARM64 Setup Assistant handoff

November 19, 2026 | WSL Ubuntu | Big Sur 11.6 build 20G165

## Startup prompt

> Continue in /mnt/build/ravynOS. The immediate deliverable is a real QEMU screenshot of readable Apple Setup Assistant and a second screenshot showing a response to input. Candidate 211 boots the installed APFS root with Recovery detached and starts the original app as UID 248. The last full GUI run, boot 227, produced 16 black frames with the display held awake. Boot 237 passed genuine cross-process IOSurface sharing in the decoder's two-plane format. Find the first missing step in the stock HEIF submission and completion path. Reuse the pinned Candidate 211 profile, run one VM at a time, attach only apfs-root-disposable.raw in snapshot mode, and keep networking off. Read AGENTS.md, PLAN.md and the latest NOTES.md before running the reproduction below.

Setup Assistant process launch is verified. A readable screen, native UI interaction, completed OOBE and the ARM desktop are still open. The unresolved blocker is the native HEIF output-completion wait. The producer or return path that fails has yet to be identified. Boot 237 was a short diagnostic and did not start Setup Assistant.

[Workspace instructions](../../AGENTS.md) · [Project plan](../../PLAN.md) · [Engineering notes](../../NOTES.md) · [Current status](installed-bigsur-status-20261119.md) · [Earlier Candidate 206 handoff](installed-bigsur-handoff-20261119.md)

## 1. Pinned environment

| Item | Reference |
| --- | --- |
| Installed system | Original Apple Big Sur 11.6 build 20G165 ARM64e userspace |
| Kernel | Local Darwin 19.6.0 `DEVELOPMENT_ARM64_BCM2837` build with ravynOS/XNU code, compatibility drivers and matched Apple providers |
| Kernel candidate | `arm64/build/recovery-apfs-01/arm-recovery-apfs-211-iosurface-struct-input/kernel-recovery-apfs.candidate` |
| SHA-256 | `cdc891a910fcf528d5d345f3fb71cef7cc1dce170361246f16e2f420d9df76fc` |
| Full GUI profile | `arm64/images/arm-bigsur-installed-boot-211-log-cache-scratch` |
| Short installed probe | `arm64/images/arm-bigsur-installed-probe-iosurface-196` |
| VM | Patched QEMU `ravyn-pi5-core`, Neoverse-V1 reference CPU, TCG, 8 GiB, four emulated vCPUs with Darwin booted `cpus=1`, 1024x768 RAM framebuffer and PL050 input |
| Storage | `apfs-root-disposable.raw` with `snapshot=on`. `disk0s2` is the APFS physical store. The APFS System volume mounts as `/` and joins Data. The HFS+ RAM image supplies a scratch volume. |
| Session | After snapshot-only staging at the single-user shell, original launchd starts WindowServer, loginwindow and Setup Assistant as `_mbsetupuser`, UID 248 in `gui/248`. |
| Policy scope | Original AMFI, Seatbelt, Quarantine and EndpointSecurity startup paths exercised. The profile carries explicit compatibility flags and the legacy extension-manager adapter. Policy acceptance remains limited to the recorded tests. |

Earlier installed boots also verified APFS System/Data grouping, persistent writes across independent VM processes, Data-template provisioning, auxiliary volume mounts, swap and userspace FIPS. The Recovery installer ran through target selection and install on the APFS disk populated from the pinned restore payload. Installed APFS boot is independently verified with Recovery detached. The x86-64 Monterey desktop under stock VMware is a separate checkpoint. Physical Pi 5 boot, native multicore bring-up and hardware GPU acceleration remain unverified on ARM.

[Candidate build metadata](../build/recovery-apfs-01/arm-recovery-apfs-211-iosurface-struct-input/candidate-build.json) · [GUI profile manifest](../images/arm-bigsur-installed-boot-211-log-cache-scratch/inputs.json) · [Installed APFS checkpoint](installed-boot-20261117.md) · [EndpointSecurity checkpoint](endpointsecurity-installed-boot-20261117.md)

## 2. How the boot got here

1. Candidate 205 reached the original app and crashed in `CVPixelBufferCreateWithIOSurface` when `CFDictionaryApplyFunction` received a NULL property dictionary. Candidate 206 populated the expected shared metadata and added the get-value and output descriptor retry paths. Boot 176 stopped before the new app run.
2. Candidate 210 panicked in boot 194 when WindowServer used an out-of-line IOSurface `setValue` descriptor before it was prepared. Candidate 211 brackets reads with prepare and complete. Boot 196 verified two 64x64 surfaces, a 17,328-byte creation request, and two 12,288-byte property round trips with matching hashes and removal. Boot 197 passed the panic and launched the real Setup Assistant.
3. APFS space pressure affected the early GUI checks. The main container is 15.16 GiB with about 179 MiB free before normal startup. macOS unmounted the scratch volume staged over the setup home in boot 209. Free space then fell to 28 MiB with `ENOSPC`. The 384 MiB HFS+ scratch volume mounted at `/private/var/db/uuidtext` held through boots 211, 212 and 215. APFS had about 84-85 MiB free, the native signature and decoder registry checks passed in `gui/248`, and the HEIF draw still stalled.
4. Native APFS growth remains open. Boot 199 passed live `fsck_apfs`, then the mounted store refused a write open with `EACCES`. DiskManagement returned `-69606` and rolled back GPT growth. Boot 203's Recovery disk tool could not start DiskArbitration or DiskManagement and stopped before selecting the disk. Native offline growth has yet to run.

[IOSurface implementation](../tools/iosurface-arm64.cpp) · [Boot 196 regression](../logs/arm-bigsur-installed-probe-iosurface-196-serial.raw) · [Boot 197 GUI launch](../logs/arm-bigsur-installed-boot-197-iosurface-struct-input-serial.raw) · [Boot 211 scratch and GUI checks](../logs/arm-bigsur-installed-boot-211-log-cache-scratch-serial.raw) · [Boot 199 resize rollback](../logs/arm-bigsur-installed-boot-199-apfs-grow-serial.raw) · [Boot 203 disk service failure](../logs/arm-bigsur-recovery-boot-203-apfs-grow-serial.raw)

## 3. Decoder evidence and corrected diagnosis

**The stock app waits for HEIF image output.** Boots 218 and 226 mapped `/System/Library/Desktop Pictures/Big Sur Graphic.heic` into Setup Assistant and the shipped `VCPHEVC.bundle` executable into the native decoder service. App stacks run through QuartzCore layer preparation, ImageIO HEIF and FigPhoto into dispatch. The decoder service was idle in late samples. Those samples leave its earlier activity and request state open.

**Boot 228 isolated the output wait.** At preferred address `0x18b7df778`, the installed MediaToolbox loads a semaphore at `[x21,#184]`. At `0x18b7df780` it calls `dispatch_semaphore_wait` with `x1=-1`. The following code locks at `x21+1000` and pops the last CFArray result at `x21+1008`. The nearby wait at `0x18b7df690` is separate. The system-domain diagnostic also had a separate synchronous LaunchServices wait during VideoToolbox initialization. Use the app's observed wait, its current cache slide and its real call targets. The cache has stripped private symbols, so record observed addresses and behavior where symbol names are approximate.

**The shipped codec can decode the asset in isolation.** Boot 214 rendered a 355x200 Apple thumbnail into a 32x32 bitmap with 574 colors by registering the shipped decoder inside the diagnostic process. Boot 215 matched its pixel hash under `gui/248`. Boot 222 rendered the exact 31,783,920-byte `Big Sur Graphic.heic` at 6016x6016 to a 748-color bitmap, SHA-256 `c04f8bff159a833792e3593e2f9a592e9cbc2a1a4433ee4b0a691761694fa3b7`. The earlier `Big Sur.heic` full-size control used a different asset. Some unregistered, registered full GUI and system-domain probes timed out. Local registration left the stock app's decoder selection untouched.

**Basic cross-process surface sharing works.** Boots 230-234 sent to a guessed registered port that proved to be launchd's. Their `kIOReturnIPCError` does not diagnose IOSurface. Boot 235 stalled during initialization before the transfer. Boot 236's shell intermediary caused `bootstrap_check_in` to return 1100. Boot 237 had launchd start `/usr/bin/python -u` directly with a declared `MachServices` name. Service check-in and lookup returned 0. A normal Mach complex message carried a genuine 1024x1024, two-plane full-range `420f` IOSurface right. The child obtained it using native IOSurface, verified the initial bytes and wrote a new value the parent observed. `RVN_SURFACE_CROSS_PROCESS_PASS` and QEMU exit 0 close that control. The stock decoder's own XPC submission and result path still require evidence.

[Installed symbolized stacks](../logs/boot-212-heic-symbolized-threads.txt) · [Boot 218 media mappings](../logs/boot-218-GUI-open-media.json) · [Boot 226 media mappings](../logs/boot-226-GUI-open-media.json) · [Boot 228 frame path](../logs/boot-228-native-frame-path.txt) · [Boot 215 GUI positive control](../logs/arm-bigsur-installed-boot-215-gui-local-vcp-serial.raw) · [Boot 222 exact asset](../logs/arm-bigsur-installed-probe-wallpaper-222-serial.raw) · [Boot 237 transfer evidence](../logs/arm-bigsur-installed-boot-237-planar-iosurface-serial.raw)

## 4. Approaches already tested

| Attempt | Outcome |
| --- | --- |
| Reduce Motion, boots 217-218 | Single-user `defaults` refused the write. Direct plist staging reached the GUI, effective app preference was unconfirmed, and frames remained black. |
| Static wallpaper, boots 219 and 222 | APFS System remount and the read-only union mount returned `EPERM`. The original HEIF remained in use. |
| Late app relaunch, boot 220 | The app PID changed after LaunchServices was running, independent `open` returned `-600`, and captured frames stayed black. |
| AppKit wallpaper setter, boot 223 | The setter returned true under UID 248, but readback still returned `DefaultDesktop.heic`. The same app HEIF wait persisted. |
| LoginUIKit cache, boots 224-226 | Native `plutil` obtained the existing setup user's GUID. The staged `lockscreen.png` was present. Setup Assistant still mapped the original HEIC. |
| Display wake, boots 226-227 | Boot 226 confirmed a PL050 event reached IOHIDSystem. Boot 227's native `caffeinate` assertion kept the display powered on. All 16 frames had zero nonblack pixels. |
| Cursor-only capture, boot 215 | The frame had 76 cursor pixels. Useful for scanout, insufficient for the setup gate. |

[Boot 223 preference and app run](../logs/arm-bigsur-installed-boot-223-setup-display-serial.raw) · [Boot 226 cache and wake](../logs/boot-226-setup-cache-harness.txt) · [Boot 227 framebuffer counts](../logs/boot-227-setup-display-awake-harness.txt)

## 5. Reproduce the normal GUI context

Run from WSL Ubuntu. Keep existing edits and known-good Recovery/x86 checkpoints. Leave `install-target.raw`, the donor input archives, `recovery-native-sandbox-85/`, `host-media-probe/libapfs_kernel.a` and `endpointsecurity-01/` in place. Use only `apfs-root-disposable.raw` with snapshot writes and `-nic none`. Verify the exact PID and QMP socket before any stop. No project ARM QEMU was active when this handoff was written.

```bash
cd /mnt/build/ravynOS
git status --short
pgrep -af '[q]emu-system-aarch64' || true
df -h arm64/logs
stat -c '%n %s %y' arm64/images/{install-target,apfs-root-disposable}.raw
sha256sum arm64/build/recovery-apfs-01/arm-recovery-apfs-211-iosurface-struct-input/kernel-recovery-apfs.candidate
test -r arm64/images/arm-bigsur-installed-boot-211-log-cache-scratch/inputs.json
```

Both disks were 68,719,476,736 bytes. The observed mtimes were `2026-11-12 02:12:25.834915152 -0600` for the original and `2026-11-17 15:25:47.987726187 -0600` for the disposable image. These were metadata checks. The QEMU runner verifies the profile's file hashes.

**Reuse the working host harness with a fresh prefix.** It stages the scratch mount, software-rendering preferences, background-job settings and the keep-awake daemon in the guest snapshot. It clears caches and update staging inside snapshot Data. Review the staging before use and keep writes in that overlay. Starting the runner alone leaves the guest at single user. With this harness the pinned profile must already exist because its fallback stages a different name.

Use an unused run number and loopback VNC display. These commands reserve `238` and `288`. Stage any observation hooks before starting the time-consuming boot. Previous full TCG diagnostics took around 20-25 minutes to reach and sample the relevant GUI state. The existing harness has a 2,400-second runner limit and samples every 75 seconds after app launch.

```bash
cd /mnt/build/ravynOS
python3 - <<'PY'
from pathlib import Path

logs = Path("arm64/logs")
profile = Path("arm64/images/arm-bigsur-installed-boot-211-log-cache-scratch")
assert (profile / "inputs.json").is_file(), profile
number = 238
display = 288
name = f"arm-bigsur-installed-boot-{number}-setup-display"
assert not list(logs.glob(f"{name}*")), name

src = logs / "boot-227-setup-display-awake.py"
dst = logs / f"boot-{number}-setup-display-awake.py"
body = src.read_text()
for old, new in (
    ("arm-bigsur-installed-boot-227-setup-display", name),
    ("rvn-setup-display-227", f"rvn-setup-display-{number}"),
    ("org.ravyn.setup-display-227", f"org.ravyn.setup-display-{number}"),
    ("'--vnc-display', '285'", f"'--vnc-display', '{display}'"),
):
    assert old in body, old
    body = body.replace(old, new)
compile(body, str(dst), "exec")
with dst.open("x") as out:
    out.write(body)
PY
mkdir -p arm64/logs/boot-238-tmp
TMPDIR="$PWD/arm64/logs/boot-238-tmp" python3 -u \
  arm64/logs/boot-238-setup-display-awake.py \
  2>&1 | tee arm64/logs/boot-238-setup-display-awake-harness.txt
```

Use the fresh `-live.json` to verify disk `snapshot=on`, `-nic none`, PID, sockets and profile. Follow `-serial.raw` for `RVN_LOG_CACHE_SCRATCH_MOUNTED`, `RVN_KEEP_DISPLAY_AWAKE`, `RVN_NORMAL_GUI_READY` and `RVN_SETUP_PID`. Check free space and IOMFB power. Drain the UART continuously once attached. During single-user staging, disable history expansion with `set +H` before sending Bash commands that contain `$!`, and keep the newlines in the UART payload. Several older runs stopped on prompt or staging errors before testing their hypotheses.

[Proven GUI harness](../logs/boot-227-setup-display-awake.py) · [Boot 227 live manifest](../logs/arm-bigsur-installed-boot-227-setup-display-live.json) · [Boot 227 serial](../logs/arm-bigsur-installed-boot-227-setup-display-serial.raw) · [QEMU runner](../tools/run-arm-graphics-console.py) · [Profile staging utility](../tools/stage-installed-apfs-profile.py)

## 6. First experiment on resume

1. **Catch the stock app's first relevant decode submission.** Arm observation before the app launches. Use the current boot's PIDs, cache slide and actual resolved call targets. Record the submitted operation, destination and immediate status where observable.
2. **Follow the result end to end.** Correlate service receipt, decode result and return callback with that same request. Determine whether the callback reaches the client, appends to the output queue and signals the observed semaphore. Take samples early enough to see workers around session creation. An idle service after the stall leaves several possible causes. Report the earliest boundary with direct evidence and any stages that remain unobserved.
3. **Run only a control that answers the outstanding question.** Compare the same native call in the successful `gui/248` thumbnail registration control or exact-asset short probe where appropriate. Keep the LaunchServices initialization wait separate. Re-run the positive IOSurface fixture if a proposed change affects surface transport.
4. **Make one evidence-driven change.** Preserve the stock app, decoder selection and native policy configuration. Exercise the closest short guest regression before a new full boot, using a fresh candidate and profile. More wallpaper, wake, or basic port tests need new evidence from the production request.

For read-only VM inspection, adapt the hard-coded run and output prefixes in `boot-223-setup-native-capture.py` and `boot-223-resolve-media-calls.py`. Review their command-line capture labels and PID map arguments. Use matching candidate kernel symbols, the new slide and new PIDs. These capture tools briefly pause the VM and resume it in `finally`. Symbolize with the installed 20G165 cache through the boot 213 single-user driver and its boot 212 template. The host-side base cache failed the installed address fingerprint. The boot 228 disassembly and resolved targets need no repeat unless the slice or observations change.

[Read-only app capture](../logs/boot-223-setup-native-capture.py) · [Live import resolver](../logs/boot-223-resolve-media-calls.py) · [Installed cache symbolization driver](../logs/boot-213-heic-symbolize-trace.py) · [Symbolizer template](../logs/boot-212-heic-symbolizer-template.py) · [Boot 237 host harness](../logs/boot-237-planar-iosurface-early-bootstrap.py) · [Boot 237 guest control](../logs/boot-237-planar-iosurface-guest.py) · [Candidate builder](../tools/build-recovery-apfs-kernel.py)

## 7. Screenshot acceptance and closeout

- Record the live manifest and serial evidence for installed APFS root, Recovery detached, app UID 248, candidate digest and profile.
- Capture a real framebuffer PNG while the VM is live. Visually verify readable original Setup Assistant controls. Keep the raw QMP PPM as evidence. Nonblack pixel counts alone are insufficient.
- Use loopback VNC or the emulated QMP input device to focus, select or continue with a visible control. Capture a second frame showing the change in the UI. A moving cursor alone does not pass.
- Keep both images, the raw captures, the serial log and QMP control log under the same run prefix. Record the input action, observations and file hashes in `NOTES.md`. If supplying a Windows copy, use the project folder under `C:\Users\Whoever\Documents\ravynOS` and retain the WSL originals.
- After capturing the evidence, quit through the exact QMP socket. Check the runner's exit record and repeat both disk metadata checks. On a failed attempt, keep the relevant stack, first failed boundary and screenshot result.

```bash
cd /mnt/build/ravynOS
run=arm-bigsur-installed-boot-238-setup-display
ctl=arm64/tools/arm-graphics-console-control.py
python3 "$ctl" --name "$run" --screenshot "$PWD/arm64/logs/$run-before-input.png"
# Use the visible native control on the same live VM before the next capture.
python3 "$ctl" --name "$run" --screenshot "$PWD/arm64/logs/$run-after-input.png"
sha256sum "arm64/logs/$run-before-input.png" "arm64/logs/$run-after-input.png"
python3 "$ctl" --name "$run" --quit
```

Once this gate passes, finish OOBE, verify account creation and cold-boot to Finder and interactive apps on a separately assigned writable target. Keep long-term APFS capacity, ARM SMP, GPU acceleration and physical Pi 5 verification as distinct acceptance checks.

[QMP screenshot and quit controller](../tools/arm-graphics-console-control.py) · [Project architecture](project-architecture.md)
