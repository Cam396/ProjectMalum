#!/usr/bin/env bash
# Reproducible pinned Mesa canary cross-build entrypoint for Project Malum.
# Policy: always pin an exact 40-char lowercase hex commit SHA; never float on main or HEAD.
#
# Usage:
#   scripts/build_mesa.sh --sha <40-hex-pin> --mesa-src <dir> --macos-sdk <dir> --work <dir>
#   scripts/build_mesa.sh --print-pin
#   scripts/build_mesa.sh --sha <40-hex-pin> --mesa-src <dir> --check-patches
#   scripts/build_mesa.sh --sha <40-hex-pin> --dry-run
set -euo pipefail

if [ "${BASH_VERSINFO[0]:-0}" -lt 4 ]; then
    echo "ERROR: scripts/build_mesa.sh requires Bash >= 4.0 (found ${BASH_VERSION:-unknown})" >&2
    exit 2
fi

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
DRM_XNU_DIR="$REPO_ROOT/malum-metal/drm-xnu"
PIN_FILE="$DRM_XNU_DIR/MESA_CANARY_SHA"
PATCHES_DIR="$DRM_XNU_DIR/mesa-patches"

MESA_SHA_ARG=""
MESA_SRC_ARG="${MESA_SRC:-}"
MACOS_SDK_ARG="${MACOS_SDK:-}"
WORK_ARG="${WORK:-}"
PRINT_PIN=0
CHECK_PATCHES=0
DRY_RUN=0

usage() {
    cat <<USAGE
Usage: scripts/build_mesa.sh [OPTIONS]  (requires Bash >= 4.0)

Options:
  --sha <pin>           Exact 40-char lowercase hex Mesa commit SHA (default: $PIN_FILE)
  --mesa-src <dir>      Path to local Mesa git repository (or set MESA_SRC)
  --macos-sdk <dir>     Path to local macOS SDK directory (or set MACOS_SDK)
  --work <dir>          Working/output directory for cross-build (or set WORK)
  --patches-dir <dir>   Patch directory (default: malum-metal/drm-xnu/mesa-patches)
  --print-pin           Print the canonical pinned Mesa SHA and exit
  --check-patches       Verify all patches apply cleanly to --sha in --mesa-src and exit
  --dry-run             Validate pin and patches and print the resolved build plan
  -h, --help            Show this help message
USAGE
}

require_arg_value() {
    if [ "$#" -lt 2 ] || [ -z "$2" ]; then
        echo "ERROR: $1 requires a non-empty value" >&2
        exit 2
    fi
}

while [ "$#" -gt 0 ]; do
    case "$1" in
        --sha)
            require_arg_value "$@"
            MESA_SHA_ARG="$2"
            shift 2
            ;;
        --mesa-src)
            require_arg_value "$@"
            MESA_SRC_ARG="$2"
            shift 2
            ;;
        --macos-sdk)
            require_arg_value "$@"
            MACOS_SDK_ARG="$2"
            shift 2
            ;;
        --work)
            require_arg_value "$@"
            WORK_ARG="$2"
            shift 2
            ;;
        --patches-dir)
            require_arg_value "$@"
            PATCHES_DIR="$2"
            shift 2
            ;;
        --print-pin)
            PRINT_PIN=1
            shift
            ;;
        --check-patches)
            CHECK_PATCHES=1
            shift
            ;;
        --dry-run)
            DRY_RUN=1
            shift
            ;;
        -h|--help)
            usage
            exit 0
            ;;
        *)
            echo "ERROR: unknown argument: $1" >&2
            usage >&2
            exit 2
            ;;
    esac
done

if [ -z "$MESA_SHA_ARG" ]; then
    if [ ! -f "$PIN_FILE" ]; then
        echo "ERROR: pin file missing: $PIN_FILE" >&2
        exit 1
    fi
    MESA_SHA_ARG="$(tr -d "[:space:]" < "$PIN_FILE")"
fi

if ! [[ "$MESA_SHA_ARG" =~ ^[0-9a-f]{40}$ ]]; then
    echo "ERROR: --sha must be an exact 40-char lowercase hex commit SHA (floating refs like main/HEAD are disallowed), got: '$MESA_SHA_ARG'" >&2
    exit 2
fi

if [ "$PRINT_PIN" -eq 1 ]; then
    printf "%s\n" "$MESA_SHA_ARG"
    exit 0
fi

if [ ! -d "$PATCHES_DIR" ]; then
    echo "ERROR: patches directory not found: $PATCHES_DIR" >&2
    exit 1
fi

mapfile -t PATCHES < <(find "$PATCHES_DIR" -maxdepth 1 -type f -name "*.patch" | sort)
if [ "${#PATCHES[@]}" -eq 0 ]; then
    echo "ERROR: no *.patch files found in $PATCHES_DIR" >&2
    exit 1
fi

if [ "$DRY_RUN" -eq 1 ]; then
    echo "MESA_SHA=$MESA_SHA_ARG"
    echo "MESA_SRC=${MESA_SRC_ARG:-<unset>}"
    echo "MACOS_SDK=${MACOS_SDK_ARG:-<unset>}"
    echo "WORK=${WORK_ARG:-<unset>}"
    echo "PATCH_COUNT=${#PATCHES[@]}"
    for p in "${PATCHES[@]}"; do
        echo "PATCH=$(basename "$p")"
    done
    exit 0
fi

if [ -z "$MESA_SRC_ARG" ] || [ ! -d "$MESA_SRC_ARG" ]; then
    echo "ERROR: --mesa-src (or MESA_SRC) must point to an existing Mesa git repository" >&2
    exit 2
fi

if ! git -C "$MESA_SRC_ARG" rev-parse --git-dir >/dev/null 2>&1; then
    echo "ERROR: --mesa-src is not a valid git repository: $MESA_SRC_ARG" >&2
    exit 2
fi

if ! git -C "$MESA_SRC_ARG" cat-file -e "${MESA_SHA_ARG}^{commit}" 2>/dev/null; then
    echo "ERROR: pinned commit $MESA_SHA_ARG not found in $MESA_SRC_ARG" >&2
    exit 1
fi

if [ "$CHECK_PATCHES" -eq 1 ]; then
    TMP_WT="$(mktemp -d "${TMPDIR:-/tmp}/mesa-patch-check.XXXXXX")"
    cleanup() {
        git -C "$MESA_SRC_ARG" worktree remove --force "$TMP_WT" >/dev/null 2>&1 || rm -rf "$TMP_WT"
    }
    trap cleanup EXIT
    git -C "$MESA_SRC_ARG" worktree prune
    git -C "$MESA_SRC_ARG" worktree add --detach --quiet "$TMP_WT" "$MESA_SHA_ARG"
    for p in "${PATCHES[@]}"; do
        if ! git -C "$TMP_WT" apply "$p"; then
            echo "ERROR: patch failed to apply cleanly at $MESA_SHA_ARG: $(basename "$p")" >&2
            exit 1
        fi
        echo "[PATCH OK] $(basename "$p")"
    done
    echo "All ${#PATCHES[@]} patches applied cleanly at $MESA_SHA_ARG"
    exit 0
fi

if [ -z "$MACOS_SDK_ARG" ] || [ ! -d "$MACOS_SDK_ARG" ]; then
    echo "ERROR: --macos-sdk (or MACOS_SDK) must point to an existing macOS SDK directory" >&2
    exit 2
fi

if [ -z "$WORK_ARG" ]; then
    echo "ERROR: --work (or WORK) must be specified for cross-build output" >&2
    exit 2
fi

export MESA_SHA="$MESA_SHA_ARG"
export MESA_SRC="$MESA_SRC_ARG"
export MACOS_SDK="$MACOS_SDK_ARG"
export WORK="$WORK_ARG"

exec bash "$DRM_XNU_DIR/build_mesa_macos.sh"
