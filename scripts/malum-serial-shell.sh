#!/usr/bin/env bash
# malum-serial-shell.sh: make the root shell on the serial console end at once when the Mac shuts down.
# Run on the Pi as root.
#
#   sudo ./malum-serial-shell.sh [--reload]          # change the job
#   sudo ./malum-serial-shell.sh --undo [--reload]   # put the saved file back
#
# Some older installs start "/bin/sh -i" on the serial console from com.ravyn.serialconsole.plist. An
# interactive shell ignores SIGTERM, so at shutdown launchd waits about 5 seconds before it kills the shell,
# and after 2 seconds it also starts a stall report. This sets the job's ExitTimeOut to 1 second. The shell
# itself, and Ctrl-C in it, work as before. Systems without the job are left alone; new images don't have it.
#
# launchd reads the file at boot. --reload also restarts the job now, which ends the shell that is open.
# The original is kept in $STATE. Compatible with stock macOS Bash 3.2.
set -euo pipefail

LABEL=com.ravyn.serialconsole
PLIST="${MALUM_SERIAL_PLIST:-/Library/LaunchDaemons/$LABEL.plist}"
STATE="${MALUM_SERIAL_STATE:-/private/var/db/malum-serial-shell}"
SECONDS_TO_EXIT=1  # launchd takes 0 as "wait forever"

die() { echo "ERROR: $*" >&2; exit 1; }
value() { plutil -extract "$1" raw -o - "$2" 2>/dev/null || true; }

UNDO=0 RELOAD=0
while [ "$#" -gt 0 ]; do
    case "$1" in
        --undo) UNDO=1 ;;
        --reload) RELOAD=1 ;;
        -h|--help) sed -n '2,14p' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *) die "unknown option '$1' (see --help)" ;;
    esac
    shift
done
[ "$(id -u)" -eq 0 ] || die "run as root (sudo $0)"

# The new file is written next to the old one, checked, and renamed over it, so there is always a complete file.
# launchd only reads names that end in .plist.
NEW="$PLIST.new"
trap 'rm -f "$NEW"' EXIT
put_in_place() {
    plutil -lint -s "$NEW" || die "the new file is not a valid plist; nothing was changed"
    mv -f "$NEW" "$PLIST"
}
reload() {
    [ "$RELOAD" -eq 1 ] || { echo "It takes effect at the next boot."; return 0; }
    launchctl bootout "system/$LABEL" 2>/dev/null || true
    # bootout can return before the job is gone; bootstrap fails until then.
    for _ in 1 2 3 4 5 6 7 8 9 10; do
        if launchctl bootstrap system "$PLIST" 2>/dev/null; then echo "The job was restarted."; return 0; fi
        sleep 1
    done
    die "launchd did not take the job back; it starts again at the next boot"
}

if [ "$UNDO" -eq 1 ]; then
    [ -f "$STATE/original.plist" ] || die "nothing to undo ($STATE/original.plist is missing)"
    cp -p "$STATE/original.plist" "$NEW"
    put_in_place
    rm -rf "$STATE"
    echo "The original job is back."
    reload
    exit 0
fi

[ -f "$PLIST" ] || { echo "No serial console job here; nothing to do."; exit 0; }
[ ! -L "$PLIST" ] || die "$PLIST is a link"
[ "$(value Label "$PLIST")" = "$LABEL" ] || die "$PLIST is not the job $LABEL"
if [ "$(value ExitTimeOut "$PLIST")" = "$SECONDS_TO_EXIT" ]; then
    echo "Already changed."
    [ "$RELOAD" -eq 0 ] || reload
    exit 0
fi
mkdir -p "$STATE"
chmod 700 "$STATE"
cp -p "$PLIST" "$STATE/original.plist"
cp -p "$PLIST" "$NEW"
plutil -replace ExitTimeOut -integer "$SECONDS_TO_EXIT" "$NEW"
chmod 644 "$NEW"  # launchd refuses a job that others can write
[ "$(value ExitTimeOut "$NEW")" = "$SECONDS_TO_EXIT" ] || die "couldn't set ExitTimeOut; nothing was changed"
put_in_place
echo "The serial console job now stops within $SECONDS_TO_EXIT second."
reload
