# Contributing to Project Malum

All human and automated contributors must follow [`AGENTS.md`](AGENTS.md).

## Supported Modules vs. Historical Research

| Path | Status | Verification Gate |
|---|---|---|
| `malum-kext/` | Active (BCM2712 + RP1 C++20 kernel drivers) | Freestanding AArch64 C++20 `-Werror` compile check + physical Pi 5 boot test |
| `malum-xlate/` | Active (EL2 stub, EL1 translation, image packing) | AArch64 `-Werror` EL2 build + opcode translation unit tests |
| `malum-metal/` | Active (VideoCore VII `MTLDevice` / Vulkan backend) | Host/board build + GPU telemetry + visual inspection |
| `malum-air2v3d/` | Active (LLVM AIR -> Mesa NIR -> V3D 7.1.7 compiler) | CMake Debug/Release build + always-active test suite (`ctest`) |
| `malum-bmc/` | Active (RP2040 BMC harness & netboot tools) | Python syntax/unit checks + explicit target safety checks |
| `arm64/`, `tools/`, `patches/`, `docs/archive/` | Historical research / archived bring-up logs | Preserved for provenance; not active build targets |

## Local Verification Entrypoint

Run the repository verification suite from a clean checkout before opening a PR:

```bash
./scripts/check.sh
```

What `scripts/check.sh` runs:
1. Repository hygiene & leak audit (`scripts/audit_repo.py` + `git diff --check`) — rejects Apple proprietary binaries, private workstation/scratch paths, and secrets.
2. Python syntax & host unit tests (`python3 -m unittest discover -s tests -v`) — covers `malum-xlate` opcode translation, `malum-kext` KPI generation, and build portability.
3. EL2 micro-hypervisor cross-compile (`aarch64-linux-gnu-gcc -Os -Wall -Wextra -Werror`) verifying binary fits the stage-0 slot.
4. `malum-kext` freestanding C++20 cross-compile (`clang++ --target=aarch64-none-elf -std=c++20 -Wall -Wextra -Werror`) against synthetic KPI stubs so every kernel driver builds cleanly without proprietary Apple inputs.
5. `malum-air2v3d` CTest execution when `llvm-config` and a built Mesa tree (`MESA_SRC_DIR`) are available.

## Toolchain & Environment Variables

Build scripts default to repo-relative paths and honor environment overrides rather than hardcoded workstation directories:

- `MALUM_WORK_DIR` — working directory for intermediate boot/kernel images (default: `./build/work`)
- `MALUM_KC_REF` — path to user-supplied reference kernelcache when injecting `malum-kext`
- `MALUM_TFTP_DIR` — optional netboot TFTP output directory
- `MESA_SRC_DIR` / `MESA_BUILD_DIR` — Mesa source/build paths for `malum-air2v3d`

## Legal & Clean-Room Boundary

- **Never** commit Apple proprietary binaries, kernelcaches, IPSWs, `.metallib` archives, private SDKs, keys, or personal paths.
- Preserve upstream attribution and licenses in [`THIRD_PARTY_NOTICES.md`](THIRD_PARTY_NOTICES.md).

## Pull Requests

Use [`.github/PULL_REQUEST_TEMPLATE.md`](.github/PULL_REQUEST_TEMPLATE.md) and distinguish host, emulator, CI, and physical-hardware verification honestly.
