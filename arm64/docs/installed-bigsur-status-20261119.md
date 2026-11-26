# Big Sur ARM64 bring-up status

November 19, 2026

## Where we are

Candidate 211 boots the installed Big Sur 11.6 system from APFS with Recovery detached. Boot 197 passed the WindowServer panic that stopped boot 194 and launched the original Setup Assistant as UID 248. All three framebuffer captures were black. Setup interaction and the desktop are still unverified.

The kernel fix prepares and completes IOSurface's out-of-line input buffers around each read. A native test verified two 64×64 surfaces, a large creation request, and two byte-for-byte 12 KiB metadata round trips.

## How close we are

The original HEVC decoder produced pixels in an isolated process. In boot 197, native signature and decoder registry probes timed out in the setup session, and Setup Assistant hit APFS out-of-space errors. Boot 211 moved the logging cache to RAM. The original Setup Assistant launched again. The same signature and discovery probes passed under UID 248, and the serial log contained no APFS `ENOSPC`. ImageIO read the correct HEIC dimensions, then stalled during drawing with both the default settings and the software preference. All three framebuffer captures were black.

The live APFS grow attempt passed Apple's filesystem check. The resize was rolled back when the mounted physical store refused the write open. The corrected Recovery-console test, boot 203, reached Apple’s disk tool. It reported that Disk Arbitration or DiskManagement could not start. The command exited before selecting or unmounting the target, so the offline resize is still untested. Boot 204 measured only 179 MiB available before startup. The installed Data volume used 667 MiB, with its biggest measured directories holding preinstalled assets and system files. Boot 208 verified that the installed APFS root can coexist with a fresh 384 MiB HFS+ RAM volume and mounted it with 375 MiB available. The first mount point, `/private/var/folders`, was denied. Boot 209 mounted that volatile volume at `/private/var/setup`. During startup macOS unmounted it. The original Setup Assistant still launched as UID 248, by which point its home had returned to the APFS Data volume with 28 MiB free. The framebuffer was black again. This run established that pre-mounting the temporary home does not hold through setup startup. Boot 209 also measured 85 MiB in the generated logging cache at `/private/var/db/uuidtext`. Boot 210 verified a fresh HFS+ mount there, a write and checksum, and a clean unmount. Boot 211 kept the cache on RAM through setup launch, with 85 MiB free on APFS versus 28 MiB in boot 209. The RAM volume was using 93 MiB, including HFS metadata. This gives the GUI test more room while native APFS expansion remains open.

Boot 212 reproduced the storage result with 84 MiB free and repeated the black framebuffer. It captured the app, drawing probes and service threads. Boot 213 resolved 204 addresses against the installed Big Sur shared cache. The system-domain control waited on a synchronous LaunchServices reply while VideoToolbox initialized Metal. In the GUI session, the default drawing probe was still traversing LaunchServices and IOSurface setup. The software-preferred probe and Setup Assistant reached the HEIF decode semaphore wait. The observed VTDecoderXPCService threads were idle at those samples. The snapshots establish where each caller waited. They leave the precise missing decoder completion open.

Boot 214 verified the original ImageIO draw call in an isolated process after registering the shipped software decoder. The Apple thumbnail produced 574 distinct colors and the full-size Big Sur image produced 881 at a 32×32 output size. The unregistered control produced a flat single-color image. Boot 215 reproduced the thumbnail’s exact pixel hash under the setup user (UID 248) with process-local registration. With no registration the GUI thumbnail timed out. The full-size image timed out in the normal GUI session even after registration, and the registered system-domain thumbnail timed out as well. The Setup Assistant process stayed on its stock decoder path and did not draw a visible screen. The VM’s captured frame showed a 76-pixel cursor on black. Boot 216 confirmed the instruction at that Setup Assistant wait passes an indefinite timeout to the semaphore call. The registered full-image probe was runnable inside CoreFoundation string comparison during its single sample, so its 60-second timeout does not establish the same wait.

The next functional gate is the first responsive Setup Assistant screen using stock decoder selection. Completing setup and cold-booting to the desktop follow. The recent full GUI diagnostic boots took roughly 20–25 minutes in QEMU TCG. The remaining time to a desktop is still uncertain.

## Setup Assistant screenshot checkpoint

Boot 218 launched Setup Assistant with the system Reduce Motion preference staged. Its captured display was black. A QEMU inspection of the live process's file mappings found `/System/Library/Desktop Pictures/Big Sur Graphic.heic`, and the associated decoder process mapped the original `VCPHEVC` plug-in. These observations narrow the asset and show that decoder discovery can reach the bundle in the live setup flow.

Boot 219 attempted a static backdrop in the disposable overlay. The guest refused the System-volume remount, so the fallback was never applied. Boot 220 confirmed a fresh Setup Assistant PID under the same setup user after LaunchServices was running. Its captures were still black. Boot 222 decoded the exact mapped 6016×6016 `Big Sur Graphic.heic` to 748 colors in an isolated ImageIO draw. The HFS union mount test in the same run was denied, and the original file still had a HEIF header. Boot 223’s AppKit setter returned success, but the effective wallpaper query still resolved to `/System/Library/CoreServices/DefaultDesktop.heic`, and the screen remained black. A live native sample confirmed Setup Assistant was still in its HEIF semaphore wait. Boot 225 found the installed LoginUIKit image lookup under `/Library/Caches/Desktop Pictures/<GUID>/`. Boot 226 staged a static PNG in the existing setup user’s cache path before launchd and confirmed the file during normal startup. Setup Assistant still mapped the original HEIC in boot 226. Its screen stayed black after pointer input reached macOS. Boot 227 held a verified display sleep assertion from startup, the display stayed powered on, and all 16 QEMU captures were black. The remaining blocker is the native HEIF draw completion. Boot 228 located the indefinite wait and the queue from which MediaToolbox expects its result. The first surface transfer probe used a child port that resolved to launchd, so it did not test sharing. Boot 237 used a dedicated native Mach service and successfully transferred a real 1024×1024 two-plane IOSurface. The child obtained the surface from the received port and changed pixels that the parent read back. The basic IOSurface handoff works. The live Setup Assistant still waits for its own HEIF result, and there is no accepted screenshot. The screenshot gate is a readable native screen and a visible response to input.

## Evidence

- [IOSurface regression, boot 196](/mnt/build/ravynOS/arm64/logs/arm-bigsur-installed-probe-iosurface-196-serial.raw)
- [Installed GUI and APFS space errors, boot 197](/mnt/build/ravynOS/arm64/logs/arm-bigsur-installed-boot-197-iosurface-struct-input-serial.raw)
- [Native live-resize attempt, boot 199](/mnt/build/ravynOS/arm64/logs/arm-bigsur-installed-boot-199-apfs-grow-serial.raw)
- [Recovery disk service failure, boot 203](/mnt/build/ravynOS/arm64/logs/arm-bigsur-recovery-boot-203-apfs-grow-serial.raw:2771)
- [Installed volume space inventory, boot 204](/mnt/build/ravynOS/arm64/logs/arm-bigsur-installed-probe-space-204-serial.raw:1148)
- [HFS+ scratch volume, boot 208](/mnt/build/ravynOS/arm64/logs/arm-bigsur-installed-probe-scratch-208-serial.raw:1199)
- [Scratch unmounted during startup, boot 209](/mnt/build/ravynOS/arm64/logs/arm-bigsur-installed-boot-209-setup-scratch-serial.raw:3820)
- [Setup launch and 28 MiB free, boot 209](/mnt/build/ravynOS/arm64/logs/arm-bigsur-installed-boot-209-setup-scratch-serial.raw:5111)
- [Generated cache inventory, boot 209](/mnt/build/ravynOS/arm64/logs/arm-bigsur-installed-boot-209-setup-scratch-serial.raw:5375)
- [Writable logging cache scratch mount, boot 210](/mnt/build/ravynOS/arm64/logs/arm-bigsur-installed-probe-scratch-210-serial.raw)
- [85 MiB free at setup launch, boot 211](/mnt/build/ravynOS/arm64/logs/arm-bigsur-installed-boot-211-log-cache-scratch-serial.raw:4314)
- [GUI signature and discovery pass, drawing stalls, boot 211](/mnt/build/ravynOS/arm64/logs/arm-bigsur-installed-boot-211-log-cache-scratch-serial.raw:4593)
- [System-domain HEIC thread capture, boot 212](/mnt/build/ravynOS/arm64/logs/boot-212-SYSTEM-capture.txt)
- [Symbolized app, decoder and LaunchServices stacks](/mnt/build/ravynOS/arm64/logs/boot-212-heic-symbolized-threads.txt)
- [Native ImageIO pixels with local decoder registration, boot 214](/mnt/build/ravynOS/arm64/logs/arm-bigsur-installed-probe-imageio-vcp-214-serial.raw:1265)
- [Native thumbnail draw under the setup user, boot 215](/mnt/build/ravynOS/arm64/logs/arm-bigsur-installed-boot-215-gui-local-vcp-serial.raw:4559)
- [Decode wait instruction analysis, boot 216](/mnt/build/ravynOS/arm64/logs/boot-216-heic-site-disassembly.txt)
- [Setup Assistant and decoder file mappings, boot 218](/mnt/build/ravynOS/arm64/logs/boot-218-GUI-open-media.json)
- [Exact wallpaper decode and rejected overlay, boot 222](/mnt/build/ravynOS/arm64/logs/arm-bigsur-installed-probe-wallpaper-222-serial.raw:1275)
- [AppKit wallpaper readback, boot 223](/mnt/build/ravynOS/arm64/logs/arm-bigsur-installed-boot-223-setup-display-serial.raw:4408)
- [Installed LoginUIKit cache lookup, boot 225](/mnt/build/ravynOS/arm64/logs/arm-bigsur-installed-probe-wallpaper-cache-225-serial.raw:1283)
- [Verified awake display and 16 black frames, boot 227](/mnt/build/ravynOS/arm64/logs/boot-227-setup-display-awake-harness.txt)
- [Resolved native frame path, boot 228](/mnt/build/ravynOS/arm64/logs/boot-228-native-frame-path.txt)
- [Verified cross-process IOSurface transport, boot 237](/mnt/build/ravynOS/arm64/logs/arm-bigsur-installed-boot-237-planar-iosurface-serial.raw:1352)
- [Engineering notes](/mnt/build/ravynOS/NOTES.md)

All test writes went to disposable QEMU snapshots. The original install image still has its recorded size and modification time.
