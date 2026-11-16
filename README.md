# ravynOS macOS userspace lab

This lab boots genuine macOS Catalina 10.15.7 userspace on a source-built ravynOS Darwin 19.6 kernel in stock VMware Workstation Pro 26.0. The VM uses VMware's generic `other-64` guest type. No unlocker or VMware executable patch is used; VMX configuration changes are documented.

The current verified milestone is a working Catalina desktop: Setup Assistant, password login, Finder, Dock, Terminal, interactive CotEditor 4.0.9 editing/save/reopen, Apple Chess gameplay, software-rendered OpenGL, automatic UTC, and native reboot/shutdown. This is real Apple userspace on the ravynOS/XNU platform stack, not an ordinary ravynOS desktop. The overall goal remains active.

## Read these first

- PLAN.md: phases, acceptance checks, remaining work.
- NOTES.md: chronological evidence and experiment outcomes.
- RUN-GUI.md: launch, inspect, log in and cleanly stop the current VM.
- DESKTOP.md: tested desktop behavior and existing-prerequisite build workflow.
- ROOT-ASSEMBLY.md: historical root-image extraction record; do not repeat destructive extraction.
- SYSTEM-REPORT.md: actual kernel/userspace/driver identity and graphics evidence.
- GRAPHICS-TEST.md: native CGL results and VLC graphics diagnosis.
- MONTEREY-ABI.md: pinned source comparison only; no Monterey runtime claim.
- SMP-DIAGNOSIS.md: live CPU registry evidence and unresolved AP startup path.
- VLC-TEST.md: downloaded VLC installation and playback failure.

## Workspace layout

Linux source/build workspace: `/mnt/build/ravynOS/`. Use it for source repositories, SDK/toolchain, downloaded inputs, build objects, Linux image tools and analysis. Windows VMware workspace: `C:\Users\Whoever\Documents\ravynOS\`. Use it for the VMX, populated Windows VMDKs, VM-specific operating notes and host-side serial/VNC helpers. Some documentation and evidence logs are mirrored; large working roots/disks are not interchangeable. In particular, the Linux `images/catalina-full-root.vmdk` is blank and must never overwrite the populated Windows Catalina disk.

The existing-prerequisite build instructions are not yet a clean-machine installer. See DESKTOP.md and Phase 4 in PLAN.md; unresolved provisioning steps remain tracked.

## Current limits

The guest exposes one usable CPU even though VMware is configured for two vCPUs. VMware SVGA3D/Metal acceleration is unavailable; the working graphics path uses the EFI GOP framebuffer and Apple Software Renderer. VLC 3.0.24 opens but cannot display video. Monterey has only been compared at source level. The last-priority concurrent alternate desktop is not implemented.
