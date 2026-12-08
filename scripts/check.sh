#!/usr/bin/env bash
# Unified local & CI verification entrypoint for Project Malum.
# Runs entirely on a Linux host without proprietary Apple binaries.
set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
cd "$REPO_ROOT"

TMP_WORK="$(mktemp -d "${TMPDIR:-/tmp}/malum-check.XXXXXX")"
trap 'rm -rf "$TMP_WORK"' EXIT

echo "=== [1/6] Repository hygiene & portability audit ==="
python3 scripts/audit_repo.py

echo "=== [2/6] Git whitespace / conflict marker check ==="
if git rev-parse --is-inside-work-tree >/dev/null 2>&1; then
    git diff --check
else
    echo "[SKIP] Not inside a git worktree"
fi

echo "=== [3/6] Deterministic Python unit tests ==="
python3 -m unittest discover -s tests -v

echo "=== [4/6] Freestanding AArch64 EL2 micro-hypervisor build (-Werror) ==="
if ! command -v aarch64-linux-gnu-gcc >/dev/null 2>&1; then
    echo "ERROR: aarch64-linux-gnu-gcc is required for EL2 verification" >&2
    exit 1
fi
cat > "$TMP_WORK/el2.ld" <<'EOF'
ENTRY(_start)
SECTIONS {
  . = 0x40080000;
  .text : { *(.text.boot) *(.text*) }
  .rodata : { *(.rodata*) }
  .data : { *(.data*) }
  .bss : { *(.bss*) *(COMMON) }
}
EOF

EL2_MAX_BYTES=10944
for target in pi5 qemu; do
    extra_defs=()
    if [ "$target" = "pi5" ]; then
        extra_defs=(-DTARGET_PI5)
    fi
    aarch64-linux-gnu-gcc -ffreestanding -nostdlib -Os -Wall -Wextra -Werror \
        -mcpu=cortex-a76 "${extra_defs[@]}" \
        -Wl,-T,"$TMP_WORK/el2.ld" \
        malum-xlate/malum_el2.S malum-xlate/malum_el2.c \
        -o "$TMP_WORK/malum_el2_${target}.elf"
    aarch64-linux-gnu-objcopy -O binary \
        "$TMP_WORK/malum_el2_${target}.elf" "$TMP_WORK/malum_el2_${target}.bin"
    sz="$(wc -c < "$TMP_WORK/malum_el2_${target}.bin")"
    echo "[EL2-${target}] built ${sz} bytes (slot limit ${EL2_MAX_BYTES} bytes)"
    if [ "$sz" -gt "$EL2_MAX_BYTES" ]; then
        echo "ERROR: EL2 ${target} binary (${sz} B) exceeds slot limit (${EL2_MAX_BYTES} B)" >&2
        exit 1
    fi
done

echo "=== [5/6] Freestanding C++20 malum-kext cross-compile (-Werror, synthetic KPI) ==="
if ! command -v clang++ >/dev/null 2>&1 || ! command -v ld.lld >/dev/null 2>&1; then
    echo "ERROR: clang++ and ld.lld are required for malum-kext verification" >&2
    exit 1
fi
python3 malum-kext/build_malum_kext.py \
    --compile-only \
    --synthetic-kpi \
    --build-dir "$TMP_WORK/kext"

echo "=== [6/6] Optional malum-air2v3d CMake + CTest (requires MESA_BUILD_DIR) ==="
if [ -n "${MESA_BUILD_DIR:-}" ] && [ -d "${MESA_BUILD_DIR}" ]; then
    BUILD_DIR="$TMP_WORK/air2v3d" bash malum-air2v3d/build_air2v3d.sh
else
    echo "[SKIP] MESA_BUILD_DIR not set; skipping malum-air2v3d LLVM/Mesa CTest"
fi

echo "=== Project Malum verification PASSED ==="
