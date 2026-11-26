# Installed ARM Big Sur: original EndpointSecurity early boot

Candidate arm-recovery-apfs-89-es boots the original installed APFS System
volume with Recovery detached. The original Big Sur11.6 endpointsecurityd
reports **Successfully set early boot clients**. It calls the genuine provider;
its original user-client selector1 returns zero. Launchd continues to its
normal service graph. A335-job snapshot has45 active services.

This does not establish full EndpointSecurity, native Sandbox enforcement,
WindowServer startup, Setup Assistant, or physical Pi support. Captures41/42
remain black. All runs use a snapshot of the disposable disk.

## Implementation and boundaries

- Extract pinned Big Sur EndpointSecurity code/data/constructors/metadata from
  the same original BootKC as APFS. Existing extraction/relocation/PAC validation
  and padded base-vtable machinery now also support this provider.
- Inventory483 external imports;481 already exist. Resolve the other two with
  real signature entitlement lookup and referenced Darwin responsible-process
  lookup. Original AMFI/Quarantine globals cannot be called before preparation.
- Initialize3554 authenticated fixups, original constructors, original kext
  start, and actual IOKit personality. A codeless OSKext metadata owner supports
  metaclass registration for code already statically linked in the kernel.
- Four real MAC callbacks receive typed v75/v80 dispatch and source call sites.
  The declared63-hook policy table is checked on registration. Early boot does
  not prove that the lazy policy registration path or all63 hooks ran.
- The multiuser reference profiles in this report have native Sandbox and AMFI
  disabled. The separate installed native-policy experiment below uses a pinned
  full-system trust cache. Rootless compatibility remains in the boot arguments,
  and the mixed-ABI experiment uses raw kernel data pointers. Both are
  development profiles.

## Reproduce

    python3 arm64/tools/build-native-endpointsecurity.py
    python3 arm64/tools/test-endpointsecurity-mac-layout.py
    python3 arm64/tools/build-recovery-apfs-kernel.py --adapt-probe --endpointsecurity --name FRESH_CANDIDATE
    python3 arm64/tools/stage-installed-apfs-profile.py --name FRESH_PROFILE --kernel arm64/build/recovery-apfs-01/FRESH_CANDIDATE/kernel-recovery-apfs.candidate --embedded-main-disk
    python3 arm64/tools/run-arm-graphics-console.py --name FRESH_RUN --profile arm64/images/FRESH_PROFILE --disk arm64/images/apfs-root-disposable.raw --snapshot --seconds 300

The focused host test checks exact field offsets/size, typed arguments,
callback denial preservation, translator behavior, and atomic rejection of an
unknown callback. It is not a runtime enforcement/race test. Non-ES candidate90
also links after always recompiling the matching source MAC hook implementations.

## Evidence and next failure

- arm64/logs/endpointsecurity-import-inventory-01.json
- arm64/logs/endpointsecurity-mac-layout-tests.json
- arm64/logs/arm-bigsur-installed-boot-41-es-serial.raw
- arm64/logs/arm-bigsur-installed-boot-42-diag-serial.raw
- arm64/logs/arm-bigsur-installed-boot-43-kmd-serial.raw
- Source-only kernel delta: arm64/docs/endpointsecurity-mac-host-source.patch

WindowServer and loginwindow are loaded but have not started. Opting in to the
existing checked legacy extension-manager adapter starts original kernelmanagerd.
It aborts: Failed to initialize cache directory:5 Input/output error.
Diagnose real cache/directory-helper behavior, then establish proper installed
native policy activation and service readiness. Do not force successful profile
application or driver-collection loading. The legacy adapter still reports real
unsupported fileset/DriverKit operations.

The diagnostic console helper is root access solely for the private lab guest.
Its host controller refuses non-snapshot disks; it installs a temporary
LaunchDaemon and helper in the snapshot, never the preserved target.

## Installed native-policy experiment through boot 85

The installed-system profile has no Recovery RAM disks. In boot 83 the
original Big Sur AMFI, Seatbelt and Quarantine policies register. The pinned
installed trust cache hits the exact launchd CDHash (0x20001) and returns
zero for a neighboring hash on a normal boot. The kernel instruction pointer
authentication self-test passes its correct and wrong modifier controls.
The mixed Darwin 19 and Big Sur C++ ABI uses raw EL1 data pointers in this
experimental profile. Full installed policy enforcement remains unverified.

- Boot 45 reached original kernelmanagerd. The dedicated root-owned 0700
  cache directory tree fixed its DARWIN_USER_CACHE_DIR lookup in that
  snapshot. The next daemon error was Sandbox policy missing.
- Boots 78–80 verify APFS scheme start, media attach, property matching and
  the AppleAPFSContainer probe. Host registry attach/detach and property
  matching use the donor slots and authenticate the address-diverse entries.
- Boot 81 proceeds past the host boolean-property release. Boot 82 goes
  through the APFS parent iterator and trips on the first signed APFS worker
  continuation at the Darwin scheduler boundary.
- Boot 83 starts all four native APFS crypto workers and reaches
  vfs_mountroot on disk0s2. The shared continuation adapter authenticates
  the incoming pointer and requires alignment and module text bounds before
  passing it to the source kernel. The next failure was a donor call to
  release a host-built memory descriptor.
- Boots 84–85 read the real containers, locate a checkpoint on disk0s3,
  and reach the original container property setup. Setup Assistant requires
  a completed installed root mount on this profile, normal daemon startup
  and a working WindowServer session.

The run names are arm-bigsur-installed-boot-78-native-registry-attach through
arm-bigsur-installed-boot-85-native-root-properties. See the corresponding
serial logs. All QEMU invocations used a disposable disk snapshot with the
network adapter absent. The original 64 GiB image kept its recorded size
and nanosecond modification time.

## Root discovery, memory regression and control through boot 98

Boots 86–91 reach volume object initialization, BSD device publication and
AppleAPFSContainer start. Boot 92 finds checkpoint XID 178 on the primary APFS
container. It panics before PID 1 starts, with 20,905 pages free and 7,062,126,592
bytes charged to libkern. The read-only VM counters are in the matching
memory-counters.json log. The 8 GiB boot 93 control uses the rebuilt
EndpointSecurity profile with Recovery detached. It mounts Macintosh HD,
passes FIPS, sets the original EndpointSecurity early boot clients and reaches
launchd early boot complete. Its snapshot had 500,791 pages free.

Boots 95 and 97 trace the abnormal allocations to OSArray::ensureCapacity
and OSDictionary::ensureCapacity. Their callers intended to release objects.
The synthesized base vtable's Big Sur free slot had been overlaid with a
Darwin 19 method and the code address became the requested capacity. Boot 98
selects the existing Darwin 19 free alias for synthesized tables and
authenticates the original free slot for native donor tables. Verified all 15
synthetic free aliases in each of APFS and EndpointSecurity against the linked
kernel. At the next registry-path fault the VM had 509,859 pages free and
1,654,784 bytes in outstanding large kalloc allocations. The experimental
trace is opt-in and leaves ordinary boot builds on their original path.

Boot 99 passes the registry name/location crash in boot 98. The next
instruction fetch fault is during a Seatbelt call into the IOKit retain
path. The unstripped PC is 0xade27ff007832fc0. Candidate 155 resolves the
host method to OSObject::retain and LR 0xfffffff007955b74 to the local
symbol _rvn_sbx_2c71b6c+8. The native-policy System mount and Setup
Assistant remain unverified.
