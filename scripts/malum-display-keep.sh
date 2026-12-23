#!/usr/bin/env bash
# malum-display-keep.sh: keep the Underscan slider of System Settings > Displays over any number of restarts.
# Run on the Pi as root. New images have it already.
#
#   ./malum-display-keep.sh --build [FILE]   # on a Mac with Xcode's command line tools: builds malum-display-keep
#   sudo ./malum-display-keep.sh             # install the program next to this script (builds it first if it can)
#   sudo ./malum-display-keep.sh --undo      # remove
#
# macOS saves the slider, but at the next login it saves "Off" in its place. This installs a launchd job that sets the
# value in use again at boot, before the login, and whenever the file with the display settings has another one. It ends
# each time; nothing stays in memory. See docs/OVERSCAN.md. Compatible with stock macOS Bash 3.2.
set -euo pipefail

LABEL=local.malum.display-keep
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="${MALUM_ROOT:-}"
JOB="$ROOT/Library/LaunchDaemons/$LABEL.plist"
OLD="$ROOT/Library/LaunchAgents/$LABEL.plist" # until December 2026, with display-keep.js
TOOL="$HERE/malum-display-keep"
DIR="$ROOT/Library/Application Support/Malum"

die() { echo "ERROR: $*" >&2; exit 1; }
build() {
    xcrun clang -arch arm64 -mmacosx-version-min=27.0 -O2 -Wall -Wextra -Werror "$HERE/malum-display-keep.c" \
        -framework CoreFoundation -framework CoreGraphics -framework ColorSync -o "$1"
    codesign --force --sign - --timestamp=none "$1"
}

UNDO=0
case "${1:-}" in
    '') ;;
    --undo) UNDO=1 ;;
    --build) build "${2:-$TOOL}"; exit 0 ;;
    -h|--help) sed -n '2,12p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) die "unknown option '$1' (see --help)" ;;
esac
[ "$(id -u)" -eq 0 ] || die "run as root (sudo $0)"

if [ "$UNDO" -eq 0 ]; then
    [ -s "$HERE/$LABEL.plist" ] || die "$HERE/$LABEL.plist is missing"
    if [ ! -s "$TOOL" ]; then
        # Without the command line tools xcrun would only open a window that offers to install them.
        xcode-select -p >/dev/null 2>&1 || die "$TOOL is missing: build it on a Mac with '$(basename "$0") --build' and copy it here"
        build "$TOOL"
    fi
fi

launchctl bootout "system/$LABEL" 2>/dev/null || true
if [ -e "$OLD" ]; then
    console="$(stat -f %u /dev/console 2>/dev/null || echo 0)"
    [ "$console" = 0 ] || launchctl bootout "gui/$console/$LABEL" 2>/dev/null || true
    rm -f "$OLD" "$DIR/display-keep.js"
fi

if [ "$UNDO" -eq 1 ]; then
    rm -f "$JOB" "$DIR/malum-display-keep"
    rmdir "$DIR" 2>/dev/null || true
    echo "Removed. macOS forgets the slider again at the second restart."
    exit 0
fi

mkdir -p "$DIR" "$ROOT/Library/LaunchDaemons"
chmod 755 "$DIR"
install -m 755 "$TOOL" "$DIR/malum-display-keep"
install -m 644 "$HERE/$LABEL.plist" "$JOB"
# bootout can return before the job is gone; bootstrap fails until then.
for _ in 1 2 3 4 5; do
    if launchctl bootstrap system "$JOB" 2>/dev/null; then echo "Installed and running."; exit 0; fi
    sleep 1
done
echo "Installed. It starts at the next boot."
