# Security Policy

## Scope & Current Security Posture

Project Malum is an **active experimental bare-metal hardware enablement and research platform** for running Apple macOS 27.2.1 (`26B131`) on non-Apple ARM64 hardware (Raspberry Pi 5 / `BCM2712` + `RP1`). **It is not currently hardened for multi-user or hostile production use.**

Known bring-up security boundaries that contributors and users must understand:

1. **ARM64e → ARMv8.2-A Binary Translation (`malum-xlate/`):** Cortex-A76 lacks ARMv8.3-A Pointer Authentication (`FEAT_PAuth`). Static and runtime translation strips PAC instructions (`PAC*`/`AUT*`/`XPAC*`) and bypasses the corecrypto FIPS `__TEXT_EXEC` hash check that depends on unmodified arm64e opcodes. This provides architectural compatibility, **not** cryptographic pointer integrity.
2. **IOKit User-Client & GPU Submission Boundary (`malum-kext/`):** `IOAccelV3DUserClient` and `IOMobileFramebufferRavynUserClient` accept untrusted userspace selectors, buffer handles, and command list submissions. Hardening per-client ownership, command list bounds/offset validation, and access controls for framebuffer/clock/debug selectors is tracked as a high-priority security milestone in [`docs/EXECUTION-LEDGER.md`](docs/EXECUTION-LEDGER.md).
3. **Physical Test Harness (`malum-bmc/`):** The RP2040 BMC HTTP/USB control interface and TFTP/DHCP scripts are designed strictly for isolated local bench networks and are **not** authenticated for exposure on untrusted networks.
4. **Destructive Storage Operations:** Any SD/NVMe flashing tool must require explicit target selection, device identity verification, and preflight checks.

## Reporting a Vulnerability

Please report security defects responsibly:

- Open a **GitHub Security Advisory** (private vulnerability report) on `https://github.com/Cam396/projectmalum/security/advisories/new`, or contact the maintainer (`@Cam396`) directly before public disclosure.
- Include the affected module, exact commit hash, reproduction steps or malformed input, and impact assessment (e.g., kernel memory corruption, arbitrary physical DMA/MMIO exposure, privilege escalation, or storage corruption).
