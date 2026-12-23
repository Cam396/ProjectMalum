#!/usr/bin/env bash
# malum-display-keep.sh: keep the Underscan slider of System Settings > Displays over any number of restarts.
# Run on the Pi as root. New images have it already.
#
#   sudo ./malum-display-keep.sh          # install
#   sudo ./malum-display-keep.sh --undo   # remove
#
# macOS saves the slider, but at the next login it saves "Off" in its place. This installs a launchd job for signed-in
# users that runs when the file with the display settings changes, sets the value in use again if the file has another
# one, and ends. Nothing stays in memory. See docs/OVERSCAN.md. Compatible with stock macOS Bash 3.2.
set -euo pipefail

LABEL=local.malum.display-keep
HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="${MALUM_ROOT:-}"
JOB="$ROOT/Library/LaunchAgents/$LABEL.plist"
DIR="$ROOT/Library/Application Support/Malum"

die() { echo "ERROR: $*" >&2; exit 1; }

UNDO=0
case "${1:-}" in
    '') ;;
    --undo) UNDO=1 ;;
    -h|--help) sed -n '2,11p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
    *) die "unknown option '$1' (see --help)" ;;
esac
[ "$(id -u)" -eq 0 ] || die "run as root (sudo $0)"

# Of the user at the screen. Others get the job at their next login.
console="$(stat -f %u /dev/console 2>/dev/null || echo 0)"
[ "$console" = 0 ] || launchctl bootout "gui/$console/$LABEL" 2>/dev/null || true

if [ "$UNDO" -eq 1 ]; then
    rm -f "$JOB" "$DIR/display-keep.js"
    rmdir "$DIR" 2>/dev/null || true
    echo "Removed. macOS forgets the slider again at the second restart."
    exit 0
fi

for f in malum-display-keep.js "$LABEL.plist"; do [ -s "$HERE/$f" ] || die "$HERE/$f is missing"; done
mkdir -p "$DIR" "$ROOT/Library/LaunchAgents"
chmod 755 "$DIR"
install -m 644 "$HERE/malum-display-keep.js" "$DIR/display-keep.js"
install -m 644 "$HERE/$LABEL.plist" "$JOB"
if [ "$console" != 0 ]; then
    # bootout can return before the job is gone; bootstrap fails until then.
    for _ in 1 2 3 4 5; do
        if launchctl bootstrap "gui/$console" "$JOB" 2>/dev/null; then echo "Installed and running."; exit 0; fi
        sleep 1
    done
fi
echo "Installed. It starts at the next login."
