#!/usr/bin/env python3
"""Repository hygiene and portability audit for Project Malum.

Checks active source modules and governance files for:
  1. Hardcoded private workstation or scratch paths.
  2. Accidental private keys or tokens.
  3. Proprietary Apple binaries (Mach-O, IPSW, DMG, metallib, kernelcache).
  4. Stale pre-rename EL2 source references in active scripts.
  5. NDEBUG-elided assert() calls inside C++ test suites.
"""
from __future__ import annotations

import re
import subprocess
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent

ACTIVE_DIRS = (
    "malum-kext",
    "malum-xlate",
    "malum-metal",
    "malum-air2v3d",
    "malum-bmc",
    "scripts",
    "tests",
    ".github",
)

ACTIVE_ROOT_FILES = (
    "README.md",
    "ROADMAP.md",
    "AGENTS.md",
    "CONTRIBUTING.md",
    "SECURITY.md",
    "pyproject.toml",
    ".clang-format",
    ".editorconfig",
)

SELF_EXEMPT_PATH_CHECK = {
    "scripts/audit_repo.py",
    "tests/test_repo_portability.py",
}

PRIVATE_PATH_PATTERNS = (
    (re.compile(r"/mnt/c/Users/"), "hardcoded Windows/WSL user path"),
    (re.compile(r"C:\\Users\\"), "hardcoded Windows user path"),
    (re.compile(r"/mnt/build/"), "hardcoded /mnt/build scratch path"),
    (re.compile(r"/home/cam\b"), "hardcoded personal home path"),
    (re.compile(r"Snapintosh-latest"), "hardcoded private scratch directory"),
    (re.compile(r"\.gemini/antigravity/"), "hardcoded agent scratch path"),
)

SECRET_PATTERNS = (
    (re.compile(r"-----BEGIN (?:RSA |EC |OPENSSH |DSA )?PRIVATE KEY-----"), "private key material"),
    (re.compile(r"\bghp_[A-Za-z0-9]{20,}\b"), "GitHub personal access token"),
    (re.compile(r"\bgithub_pat_[A-Za-z0-9_]{20,}\b"), "GitHub fine-grained token"),
    (re.compile(r"\bAKIA[0-9A-Z]{16}\b"), "AWS access key ID"),
)

FORBIDDEN_EXTENSIONS = {
    ".ipsw",
    ".dmg",
    ".metallib",
    ".dylib",
    ".macho",
}

MACHO_MAGICS = (
    b"\xcf\xfa\xed\xfe",  # MH_MAGIC_64
    b"\xfe\xed\xfa\xcf",  # MH_CIGAM_64
    b"\xce\xfa\xed\xfe",  # MH_MAGIC
    b"\xfe\xed\xfa\xce",  # MH_CIGAM
    b"\xca\xfe\xba\xbe",  # FAT_MAGIC (note: also Java class, none expected in repo)
    b"\xbe\xba\xfe\xca",  # FAT_CIGAM
)


def list_tracked_files() -> list[str]:
    try:
        out = subprocess.check_output(
            ["git", "ls-files", "-z"],
            cwd=REPO_ROOT,
        )
        return [p for p in out.decode("utf-8", errors="surrogateescape").split("\0") if p]
    except (subprocess.CalledProcessError, FileNotFoundError):
        files: list[str] = []
        for p in REPO_ROOT.rglob("*"):
            if p.is_file() and ".git" not in p.parts:
                files.append(p.relative_to(REPO_ROOT).as_posix())
        return sorted(files)


def is_active_file(rel: str) -> bool:
    if rel in ACTIVE_ROOT_FILES:
        return True
    first = rel.split("/", 1)[0]
    return first in ACTIVE_DIRS


def main() -> int:
    violations: list[str] = []
    tracked = list_tracked_files()

    for rel in tracked:
        path = REPO_ROOT / rel
        if not path.is_file():
            continue

        # 1. Proprietary binary / forbidden artifact check across entire tracked tree
        suffix = path.suffix.lower()
        name_lower = path.name.lower()
        if suffix in FORBIDDEN_EXTENSIONS or name_lower.startswith("kernelcache"):
            violations.append(f"{rel}: forbidden proprietary binary artifact")
            continue

        try:
            raw = path.read_bytes()
        except OSError as exc:
            violations.append(f"{rel}: failed to read file ({exc})")
            continue

        if len(raw) >= 4 and raw[:4] in MACHO_MAGICS:
            violations.append(f"{rel}: tracked Mach-O binary detected")
            continue

        # Only run text scans on active modules + governance files
        if not is_active_file(rel):
            continue
        if b"\x00" in raw[:4096]:
            continue

        text = raw.decode("utf-8", errors="replace")
        lines = text.splitlines()

        if rel not in SELF_EXEMPT_PATH_CHECK:
            for lineno, line in enumerate(lines, 1):
                for rx, desc in PRIVATE_PATH_PATTERNS:
                    if rx.search(line):
                        violations.append(f"{rel}:{lineno}: {desc}")
                for rx, desc in SECRET_PATTERNS:
                    if rx.search(line):
                        violations.append(f"{rel}:{lineno}: {desc}")

        # Active Python scripts must not invoke pre-rename vma2_el2.{S,c}
        if rel.endswith(".py") and rel not in SELF_EXEMPT_PATH_CHECK:
            for lineno, line in enumerate(lines, 1):
                if re.search(r"""["']vma2_el2\.[Sc]["']""", line):
                    violations.append(f"{rel}:{lineno}: stale vma2_el2 source reference (use malum_el2)")

        # C++ tests must not rely on NDEBUG-elided assert()
        if rel.startswith("malum-air2v3d/tests/") and rel.endswith((".cpp", ".cc", ".c", ".h", ".hpp")):
            for lineno, line in enumerate(lines, 1):
                if re.search(r"\bassert\s*\(", line):
                    violations.append(f"{rel}:{lineno}: bare assert() is stripped in Release (-DNDEBUG) builds; use MALUM_CHECK()")

    if violations:
        print(f"[AUDIT] FAILED with {len(violations)} violation(s):", file=sys.stderr)
        for v in violations:
            print(f"  - {v}", file=sys.stderr)
        return 1

    active_count = sum(1 for r in tracked if is_active_file(r))
    print(f"[AUDIT] PASS ({len(tracked)} tracked files checked for binaries; {active_count} active files scanned)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
