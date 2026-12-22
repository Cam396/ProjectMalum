#!/usr/bin/env bash
# malum-nvram-store.sh: give an existing install the file that keeps NVRAM variables across restarts.
#
# The kext stores them in PI5NVRAM.BIN, 64 KiB of zeros at first, on the FAT boot partition of the startup
# disk. New installs already have it. Run this once on the Pi, or on another computer with the card's boot
# partition as argument, then restart. The kext never creates, resizes or moves the file.
#
# Compatible with stock macOS Bash 3.2.

set -euo pipefail

NAME="PI5NVRAM.BIN"
BYTES=65536

usage() {
    cat <<'EOF'
Usage: malum-nvram-store.sh [--status | --reset] [BOOT_FOLDER]

  (no option)   Create PI5NVRAM.BIN on the boot partition if it isn't there
  --status      Show the file and, on the Pi, whether the running kernel uses it
  --reset       Empty the file: saved variables are gone after the next restart
  BOOT_FOLDER   The mounted boot partition (the folder with config.txt).
                Default: the startup disk's, mounted for the time needed (root)
EOF
}

die() {
    echo "malum-nvram-store: error: $*" >&2
    exit 1
}

MODE=create
BOOT=""
MOUNTED=""
while [ $# -gt 0 ]; do
    case "$1" in
        --status) MODE=status ;;
        --reset) MODE=reset ;;
        -h | --help) usage && exit 0 ;;
        -*) usage >&2 && exit 2 ;;
        *) [ -z "$BOOT" ] || die "one boot folder only"; BOOT="$1" ;;
    esac
    shift
done

cleanup() {
    [ -z "$MOUNTED" ] || diskutil unmount "$MOUNTED" >/dev/null || echo "could not unmount $MOUNTED" >&2
}
trap cleanup EXIT

# The FAT partition with config.txt on the disk that holds the startup volume's APFS container.
find_boot() {
    local store disk part mnt
    store="$(diskutil info / | awk -F: '/APFS Physical Store/ {gsub(/ /, "", $2); print $2; exit}')"
    [ -n "$store" ] || die "can't tell which disk macOS started from; pass the boot folder"
    disk="${store%s*}"
    for part in $(diskutil list "$disk" | awk '$2 ~ /^(EFI|Microsoft|DOS_FAT|Windows_FAT)/ {print $NF}'); do
        mnt="$(diskutil info "$part" | awk -F': *' '/Mount Point/ {print $2; exit}')"
        if [ -z "$mnt" ]; then
            [ "$(id -u)" = 0 ] || die "run this with sudo, or pass the boot folder"
            diskutil mount "$part" >/dev/null || continue
            MOUNTED="$part"
            mnt="$(diskutil info "$part" | awk -F': *' '/Mount Point/ {print $2; exit}')"
        fi
        if [ -n "$mnt" ] && [ -f "$mnt/config.txt" ]; then
            BOOT="$mnt"
            return
        fi
        cleanup
        MOUNTED=""
    done
    die "no boot partition with config.txt on $disk; pass the boot folder"
}

if [ "$MODE" = status ] && command -v ioreg >/dev/null 2>&1; then
    state="$(ioreg -r -c IOService -n MalumNVRAM -d 1 | awk -F'"' '/"MalumNVRAMStore"/ {print $4; exit}')"
    echo "running kernel: ${state:-no NVRAM store in this image}"
fi
[ -n "$BOOT" ] || find_boot
[ -f "$BOOT/config.txt" ] || die "$BOOT has no config.txt, so it isn't the boot partition"
FILE="$BOOT/$NAME"

size=""
if [ -e "$FILE" ]; then
    [ -f "$FILE" ] || die "$FILE is not a file"
    size="$(wc -c <"$FILE" | tr -d ' ')"
fi

case "$MODE" in
    status)
        echo "$FILE: ${size:-not there}${size:+ bytes}"
        ;;
    create | reset)
        if [ -n "$size" ] && [ "$size" != "$BYTES" ]; then
            die "$FILE has $size bytes instead of $BYTES; delete it and run this again"
        fi
        if [ -n "$size" ] && [ "$MODE" = create ]; then
            echo "$FILE is already there"
            exit 0
        fi
        # conv=notrunc keeps an existing file's clusters. One write makes a new file as contiguous as it gets.
        dd if=/dev/zero of="$FILE" bs="$BYTES" count=1 conv=notrunc 2>/dev/null || die "can't write $FILE"
        sync
        [ "$(wc -c <"$FILE" | tr -d ' ')" = "$BYTES" ] || die "$FILE came out with the wrong size"
        if [ "$MODE" = reset ]; then
            echo "$FILE emptied. If macOS runs from this disk, restart now: it stops saving until then."
        else
            echo "$FILE created. Variables are kept from the next restart on."
        fi
        ;;
esac
