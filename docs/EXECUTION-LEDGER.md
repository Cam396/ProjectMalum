# Project Malum — Engineering Execution Ledger

This ledger tracks verified engineering milestones, reproducible validation evidence (explicitly separating host/CI checks from physical Raspberry Pi 5 silicon validation), prioritized security and architecture backlog items, and key Architecture Decision Records (ADRs).

---

## 1. Quality Infrastructure & Portability Audit (`qa/engineering-foundation`)

| Audit Item | Baseline State | Action Taken | Verification |
|---|---|---|---|
| Root engineering instructions | Missing | Added [`AGENTS.md`](../AGENTS.md) | Tracked, referenced in `README.md` |
| Governance & security disclosure | Missing | Added [`CONTRIBUTING.md`](../CONTRIBUTING.md), [`SECURITY.md`](../SECURITY.md), [`.github/CODEOWNERS`](../.github/CODEOWNERS), [`.github/PULL_REQUEST_TEMPLATE.md`](../.github/PULL_REQUEST_TEMPLATE.md) | Tracked |
| Shared formatting configs | Missing | Added `.editorconfig`, `.clang-format`, `pyproject.toml` | Tracked |
| Hardcoded host/scratch paths | 15 active files contained personal host/build paths | Replaced with repo-relative paths and environment overrides (`MALUM_WORK_DIR`, `MALUM_KC_REF`, `MESA_BUILD_DIR`, `BUILD_DIR`); enforced by `scripts/audit_repo.py` | `./scripts/check.sh` (`[AUDIT] PASS`) |
| Stale pre-rename build refs | `malum_pack.py` & `boot_vma2_qemu.py` referenced `vma2_el2.{S,c}` | Updated to `malum_el2.{S,c}`; guarded in `scripts/audit_repo.py` | `./scripts/check.sh` |
| `NDEBUG`-elided C++ tests | `malum-air2v3d/tests/test_air2v3d.cpp` used bare `assert()` under `-DCMAKE_BUILD_TYPE=Release` | Replaced with always-active `MALUM_CHECK()`; guarded in `scripts/audit_repo.py` & `tests/test_repo_portability.py` | `./scripts/check.sh` |
| Proprietary-free CI builds | `malum-kext` required Apple kernelcache to link | Added `--synthetic` mode in `malum-kext/gen_vma2_kpi.py` and `--synthetic-kpi` in `malum-kext/build_malum_kext.py` | `clang++ --target=aarch64-none-elf -std=c++20 -Wall -Wextra -Werror` passes cleanly |
| Automated CI & host tests | Missing from tracked tree | Added `scripts/check.sh`, `tests/` (16 deterministic unit tests), and `.github/workflows/ci.yml` | Verified in clean isolated clone |

---

## 2. Verified Milestones & Evidence Boundary

### A. Host / CI Verified (No Proprietary Apple Binaries Required)

Command: `./scripts/check.sh`

- `scripts/audit_repo.py`: scans all tracked files for Mach-O/IPSW/DMG/metallib/kernelcache artifacts and all active modules for private workstation paths, secrets, stale `vma2_el2` paths, and bare `assert()` in `malum-air2v3d/tests/`.
- `git diff --check`: enforces clean whitespace and no conflict markers.
- `python3 -m unittest discover -s tests -v`: 16 deterministic tests covering `malum-xlate/malum_xlate.py` instruction rewrites/bounds/atomic CLI, `malum-kext/gen_vma2_kpi.py` synthetic mode & error paths, active Python syntax compilation, and test hygiene.
- Freestanding AArch64 EL2 build (`aarch64-linux-gnu-gcc -ffreestanding -nostdlib -Os -Wall -Wextra -Werror -mcpu=cortex-a76`): verifies both Pi 5 (`-DTARGET_PI5`, `8,648 B <= 10,944 B`) and QEMU (`8,000 B <= 10,944 B`).
- Freestanding C++20 `malum-kext` cross-compile (`clang++ --target=aarch64-none-elf -std=c++20 -Wall -Wextra -Werror --synthetic-kpi`): verifies all 8 drivers compile and link cleanly (`RX = 74,923 B`, `RW = 3,465 B`).
- Optional `malum-air2v3d` CMake + CTest step runs when `MESA_BUILD_DIR` is provided; otherwise logs `[SKIP]` explicitly.

### B. Physical Raspberry Pi 5 Silicon Verified (`BCM2712` + `RP1`, macOS 27.2.1 `26B131`)

> Note: Physical hardware tests require a user-supplied macOS 27.2.1 (`26B131`) root volume and physical Raspberry Pi 5 (8 GB) attached to the `malum-bmc` harness. These runs are not executed in GitHub Actions CI.

| Milestone | Hardware Target & Conditions | Observed Measurements |
|---|---|---|
| Pure-EL1 Boot & Aqua Desktop (Boot 65) | Pi 5 8 GB, `BCM2712` 4× Cortex-A76, `V3D 7.1.7` @ 1.0 GHz, `1920×1080` swapchain | `WindowServer`, `Finder`, `Dock`, `WallpaperAgent` live with `0` crashes in capture run; `sel=8` & `sel=11` HW GPU active |
| V3D 7.1.7 3D / Compute / TFU (Boot 65) | Pi 5 8 GB, `V3D 7.1.7` 16-QPU @ 1.0 GHz, 3,276 tris/frame indexed + 16× aniso TMU | `226.3 FPS` (`314.5 HW-FPS`) @ 720p; `115.8 FPS` (`139.0 HW-FPS`) @ 1080p; `246.4 GFLOPS` FP32 CSD; `3,170–3,435 MB/s` TFU blit; `errs=0/262,144` SAXPY |
| SDHCI UHS-I SDR104 (Boots 66–75) | BCM2712 SDHCI, 200 MHz + `CMD19` tuning + 64-bit ADMA2 `512 KiB` + Auto-`CMD23` | `82–83 MiB/s` sustained APFS root reads |
| RP1 Cadence GEM Gigabit `en0` (Boot 74) | RP1 `0x1c00100000`, `BCM54213PE PHY@1`, 512/512 uncached rings, `RC_BAR4` 64 GiB DMA, HW TX/RX CSUM | `920.5 Mbps` RX / `864.9 Mbps` TX; `117.8 µs` min / `127.8 µs` p50 TCP RTT; `0.000%` loss (`0` retransmits, `0` dup ACKs, `0` `Ierrs`/`Oerrs` over `134.3 MB` / `117,233` pkts) |
| EL2 `WFE` Fast-Path (Boot 74) | `malum_el2.c`: `0 µs` EL0/IRQ-enabled `WFE`, `5 µs` cap on EL1 IRQ-masked `WFE` | Cross-process `pipe` ping-pong reduced from `560.8 µs/rt` to `17.2 µs/rt` (`32.6×` speedup) |
| RP1 USB 3.0 xHCI & VSync HDMI (Boot 75) | RP1 Synopsys DWC3 (`xHCI0` + `xHCI1`) + `IOHIDDevice`, 2× virtual-height 60 Hz VSync scanout | Both xHCI controllers online (`ports=3+3`, `slots=16`, `USBCMD.RS=1`, `USBSTS.HCH=0`); double-buffered 60 Hz VSync scanout active |

---

## 3. Prioritized Security & Architecture Backlog

Tracked explicitly per `AGENTS.md §4` and `§2` before general/multi-user use:

1. **P0 Security — `IOAccelV3DUserClient` trust-boundary hardening (`malum-kext/malum_v3d_service.cpp`)**
   - Enforce per-client BO handle ownership tracking (prevent cross-client handle forgery/aliasing).
   - Validate GPU VA, byte offset, size overflow, and command-list length bounds on every external method selector before programming V3D MMU or CLE registers.
   - Gate privileged clock/telemetry or raw MMIO selectors behind explicit entitlement/root checks.
2. **P0 Security — `IOMobileFramebufferRavynUserClient` surface mapping validation (`malum-kext/display_bcm2712.cpp`)**
   - Validate `IOSurface` mapping dimensions, stride, and client access policy on framebuffer sharing paths.
3. **P1 Compiler — Live on-device `malum-air2v3d` runtime pipeline (`malum-metal/` + `malum-air2v3d/`)**
   - Connect `malum-air2v3d` (`AIR -> NIR -> V3D 7.1.7 QPU`) into `malum-metal`'s runtime shader library loader so arbitrary third-party `.metallib` binaries compile on-device rather than relying only on pre-compiled shader tables.
4. **P1 Bench Safety — `malum-bmc/host/` flashing & network helpers**
   - Add explicit target device identity checks and `--dry-run` support to `pi5_flash_apfs_to_sd.py`.
   - Keep `malum-bmc` HTTP/UDP bench scripts bound to explicit lab interfaces and documented as unauthenticated test tooling.
5. **P2 Maintainability — Incremental decomposition of >1,000-line handwritten files**
   - Current oversized handwritten files (tracked; do not split without functional motivation per `AGENTS.md §2`):
     - `malum-metal/MalumV3DMetal.m` (4,646 lines — planned boundary: resources / pipelines / encoders / command submission)
     - `malum-kext/sdhci_bcm2712.cpp` (1,330 lines)
     - `malum-kext/eth_rp1_macb.cpp` (1,158 lines)
     - `malum-kext/v3d71_hw.cpp` (1,103 lines)
     - `malum-metal/v3d71_hw_engine.h` (1,070 lines)
   - Exempt Mesa-generated files: `malum-metal/v3d_packet_v71_pack.h` (5,442 lines), `malum-metal/v3d71_shaders_gen.h` (808 lines).

---

## 4. Architecture Decision Records (ADRs)

### ADR-001: Pure-EL1 Execution (`HCR_EL2.VM = 0`)
- **Context:** Standard hypervisors incur Stage-2 page-table walk overhead and MMIO trap latency on every memory access and page fault.
- **Decision:** Keep Stage-2 translation permanently disabled (`HCR_EL2.VM = 0`) and run translated XNU and unmodified macOS userspace natively at EL1/EL0, using EL2 strictly as a minimal SMP/IRQ/WFE trampoline (`<= 10,944 B`).
- **Consequences:** Native CPU/memory throughput; requires static `arm64e` -> ARMv8.2-A translation (`malum-xlate`) and explicit documentation that PAC rewriting is architectural compatibility rather than cryptographic pointer integrity.

### ADR-002: Differentiated EL2 `WFE` Fast-Path (`0 µs` / `5 µs`)
- **Context:** Trapping every `WFE` unconditionally caused `560.8 µs` IPC stalls, while disabling `HCR_EL2.TWE` completely hung XNU's `machine_idle()` (which executes `WFE` in EL1 with `SPSR.I = 1` expecting GIC-400 virtual IRQ wakeup).
- **Decision:** Return in `0 µs` for EL0 or IRQ-enabled `WFE` spinlocks, and cap EL1 IRQ-masked `WFE` waits at `5 µs` with GIC-400 relay check.
- **Consequences:** `32.6×` faster cross-process IPC (`17.2 µs/rt`) while preserving idle wakeup correctness.

### ADR-003: Hole-Free 64 GiB `RC_BAR4` Inbound DMA + Uncached Descriptor Rings
- **Context:** Default PCIe inbound windows fragmented RAM above 4 GiB and cached descriptor rings risked DMA coherency stalls on BCM2712/RP1.
- **Decision:** Map RP1 `RC_BAR4` cleanly at `0x10_0000_0000 -> Host 0x0` (64 GiB contiguous) and allocate 512/512 GEM TX/RX rings via uncached `ml_io_map` with 128-bit bus width (`GEM_DBW128`) and hardware TX/RX checksumming.
- **Consequences:** Line-rate Gigabit throughput (`920.5 Mbps` RX / `864.9 Mbps` TX) with `0.000%` packet loss and zero bounce-buffer copies.

### ADR-004: Synthetic KPI Mode for Proprietary-Free Host/CI Builds
- **Context:** Linking `malum-kext` normally extracts symbol addresses and IOKit vtable slots from a user-supplied macOS kernelcache, which cannot exist in CI or open-source checkouts.
- **Decision:** Provide `gen_vma2_kpi.py --synthetic` and `build_malum_kext.py --synthetic-kpi` to emit deterministic stub addresses and verified macOS 27.2.1 slot indices for `-Wall -Wextra -Werror` cross-compilation.
- **Consequences:** Every PR and contributor can verify freestanding C++20 compilation and linking without proprietary Apple files; real hardware images still require extracting KPIs from the user's own kernelcache.
