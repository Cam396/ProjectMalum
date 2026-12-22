#!/bin/sh
# malum-plugin-try.sh: run a Metal plug-in build on an installed Malum system until the next restart.
#
#   sudo ./malum-plugin-try.sh on MalumV3DMetal.bundle     new processes load this build, Safari's included
#   sudo ./malum-plugin-try.sh off                         back to the installed one (or just restart)
#   sudo ./malum-plugin-try.sh status
#
# The System volume can't be written while it's running, and a copy in /Library/GPUBundles only works for processes
# whose sandbox may map code from there. Safari's GPU process may not. This mounts a RAM disk with the build over
# /System/Library/Extensions/MalumV3DMetal.bundle, which every sandbox that allows Metal allows, and an empty one over
# /Library/GPUBundles, which Metal would search first. No file on disk and no sandbox rule changes.
#
# Running processes keep the plug-in they have: quit Safari and open it again; WindowServer needs a new login.
# Both CDHashes of the build must be in the trust cache of the running kernel. SIP must allow it, as Malum's
# development images do. A folder has to exist at the first path, so a plug-in must be installed there.
set -eu

NAME=MalumV3DMetal.bundle
SYSTEM="${MALUM_TRY_SYSTEM:-/System/Library/Extensions}/$NAME"
LIBRARY="${MALUM_TRY_LIBRARY:-/Library/GPUBundles}"

die() { echo "malum-plugin-try: $*" >&2; exit 1; }
covered() { /sbin/mount | grep -qF " on $1 (tmpfs"; }
cdhash() { codesign -dvvv "$1" 2>&1 | sed -n 's/^CDHash=//p'; }
hide_library() {
    mount_tmpfs -o nobrowse -s 1m "$LIBRARY" && chmod 755 "$LIBRARY"
}
# Both RAM disks go or both stay. With only the one over $SYSTEM left, Metal finds the old copy in $LIBRARY first,
# and Safari has no GPU without any message.
uncover_both() {
    if covered "$LIBRARY"; then umount "$LIBRARY" 2>/dev/null || return 1; fi
    covered "$SYSTEM" || return 0
    if umount "$SYSTEM" 2>/dev/null; then return 0; fi
    hide_library || die "HALF OFF: $SYSTEM is in use and $LIBRARY can't be covered again. Restart the Mac"
    return 1
}

case "${1:-}" in
on)
    [ "$(id -u)" = 0 ] || die "run it with sudo"
    bundle="${2:-}"
    [ -x "$bundle/Contents/MacOS/MalumV3DMetal" ] || die "usage: $0 on MalumV3DMetal.bundle"
    codesign --verify --strict --all-architectures "$bundle" || die "$bundle is not signed correctly"
    if covered "$SYSTEM" || covered "$LIBRARY"; then die "a build is already being tried: run '$0 off' first"; fi
    [ -d "$SYSTEM" ] || die "no plug-in is installed at $SYSTEM"
    [ -d "$LIBRARY" ] || die "no $LIBRARY"
    megabytes=$(($(du -sk "$bundle" | cut -f1) / 1024 + 16))
    trap 'covered "$LIBRARY" && umount "$LIBRARY"; covered "$SYSTEM" && umount "$SYSTEM"; echo "nothing changed" >&2' EXIT
    mount_tmpfs -o nobrowse -s "${megabytes}m" "$SYSTEM"
    cp -R "$bundle/Contents" "$SYSTEM/"
    chown -R 0:0 "$SYSTEM"
    chmod -R u+rwX,go+rX,go-w "$SYSTEM"
    # not codesign: macOS adds .fseventsd to the RAM disk, which the bundle check counts as a foreign file
    diff -r "$bundle/Contents" "$SYSTEM/Contents" || die "the copy differs"
    hide_library
    trap - EXIT
    echo "trying $(cdhash "$SYSTEM") until the next restart"
    ;;
off)
    [ "$(id -u)" = 0 ] || die "run it with sudo"
    for _ in 1 2 3 4 5; do # a process that has just quit can hold it a few seconds longer
        if uncover_both; then echo "back to the installed plug-in"; exit 0; fi
        sleep 2
    done
    echo "still using it:" >&2
    lsof -- "$SYSTEM" 2>/dev/null | awk 'NR > 1 { print "  " $1 " (" $2 ")" }' | sort -u >&2
    die "NOT off, still trying $(cdhash "$SYSTEM"): quit Safari and other Metal apps and run it again, or restart the Mac"
    ;;
status)
    if covered "$SYSTEM"; then echo "trying: $(cdhash "$SYSTEM")"; else echo "installed: $(cdhash "$SYSTEM")"; fi
    if covered "$SYSTEM" && ! covered "$LIBRARY"; then echo "HALF OFF: run '$0 off' again, or restart the Mac"; fi
    if [ -d "$LIBRARY/$NAME" ]; then echo "found first, not usable by Safari: $(cdhash "$LIBRARY/$NAME") in $LIBRARY"; fi
    ;;
*)
    sed -n '2,7s/^# \{0,1\}//p' "$0"
    exit 2
    ;;
esac
