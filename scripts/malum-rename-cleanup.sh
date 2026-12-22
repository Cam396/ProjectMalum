#!/bin/bash
# Run on the Pi after the update that renamed RavynV3DMetal to MalumV3DMetal (pre-rename name, kept here on purpose).
#   malum-rename-cleanup.sh          report what is left from before
#   sudo malum-rename-cleanup.sh -f  remove the old Metal plug-in, once the new one is in use
# The kernel names the plug-in Metal loads, so the old bundle does nothing next to the new one. It's removed only
# after the new pair works: until then, booting the previous image needs it.
set -euo pipefail
export PATH=${MALUM_TEST_PATH:-/usr/bin:/bin:/usr/sbin:/sbin}
root=${MALUM_TEST_ROOT:-}
old=Ravyn # pre-rename
plugins=$root/Library/GPUBundles

left=0
kernel=$(ioreg -r -c MalumV3DAccelerator -d 1 | sed -n 's/.*"MetalPluginName" = "\(.*\)"/\1/p' | head -1)
if [ "$kernel" != MalumV3DMetal ]; then
    echo "This kernel is from before the rename. Boot the new image first; nothing was changed."
    exit 1
fi
if [ ! -d "$plugins/MalumV3DMetal.bundle" ] && [ ! -d "$root/System/Library/Extensions/MalumV3DMetal.bundle" ]; then
    echo "MalumV3DMetal.bundle isn't installed. Copy the one built with this image to the drive and restart."
    exit 1
fi
for item in "$plugins/${old}V3DMetal.bundle" "$root/usr/local/lib/lib${old}V3DVulkan.dylib"; do
    [ -e "$item" ] || continue
    if [ "${1:-}" != -f ]; then
        echo "old: ${item#"$root"} (remove it with -f)"
        left=1
    elif ! vmmap "$(pgrep -x WindowServer)" 2>/dev/null | grep MalumV3DMetal.bundle > /dev/null; then
        echo "WindowServer isn't using MalumV3DMetal.bundle, so ${item#"$root"} stays. Run this with sudo, on the desktop."
        exit 1
    else
        rm -rf "$item"
        echo "removed: ${item#"$root"}"
    fi
done
# Command-line tools look their driver up by class name. One built before the rename finds nothing on this kernel.
while IFS= read -r file; do
    echo "old tool: ${file#"$root"} (install the version that came with this image)"
    left=1
done < <(grep -rlE "${old}(Pi5|RP1|V3D|BCM)" "$root/usr/local/bin" "$root/usr/local/sbin" "$root/usr/local/libexec" \
    "$root/Library/LaunchDaemons" "$root/Library/LaunchAgents" 2>/dev/null || true)
[ "$left" = 1 ] || echo "Nothing is left from before the rename."
