#!/bin/bash
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
INPUTS="${MALUM_GRAPHICS_INPUTS:-$ROOT/build/downloads}"
B="${1:?pass the signed bundle executable path}"
python3 -B - "$B" <<'PYTEST'
import os, pathlib, sys
image = pathlib.Path(sys.argv[1]).read_bytes()
diagnostics = os.environ.get("MALUM_GRAPHICS_DIAGNOSTICS", "0") == "1"
for flag in ("off", "on", "trace", "perf_reset", "perf_frames", "present_timing"):
    path = ("/private/tmp/malum_" + flag).encode() + b"\0"
    if (path in image) != diagnostics:
        sys.exit(f"Unexpected diagnostic flag in driver configuration: {flag}")
PYTEST
principal=$(plutil -extract NSPrincipalClass raw -o - "$(dirname "$B")/../Info.plist")
mkdir -p "$ROOT/build/tests/metal/caps"
cd "$ROOT/build/tests/metal"
for t in bundle_host_test texture_bindings inline_data layer_caps_test ycc2p_ivars deferred_test ws_fn_test mip_host_test cs_honest_test fill_host_test copy_host_test tile_host_test ws_air_host_test swz_host_test tt_host_test caps_host_test surfuse_host_test ms_host_test lay_host_test stitch_refl_test blitall_host_test smp_host_test vis_host_test vst_host_test par_host_test bar_host_test p3_host_test p4_host_test sim_host_test surface_size_test lifetime_host_test; do
  xcrun clang "-DMALUM_DEVICE_CLASS=\"$principal\"" -I"$ROOT/malum-air2v3d/runtime" -I"$ROOT/malum-metal/v3d" -fobjc-arc -g -framework Foundation -framework Metal -framework IOSurface -framework CoreVideo -framework QuartzCore "$ROOT/tests/metal/$t.m" -o "$t"
done
mkdir -p surfuse; cp surfuse_host_test surfuse/WindowServer
# WebKit's ANGLE on the plug-in: the library half stands in for the accelerator, so it must be there at launch
webgl=(-I"$ROOT/malum-kext" -fobjc-arc -g -framework Foundation -framework Metal -framework IOSurface -framework IOKit "$ROOT/tests/metal/webgl_host_test.m")
xcrun clang -DWEBGL_HOST_INTERPOSE -dynamiclib -install_name @executable_path/libwebglhost.dylib "${webgl[@]}" -o libwebglhost.dylib
xcrun clang "-DMALUM_DEVICE_CLASS=\"$principal\"" "${webgl[@]}" libwebglhost.dylib -o webgl_host_test
xcrun clang "-DMALUM_DEVICE_CLASS=\"$principal\"" -fobjc-arc -g -framework Foundation -framework Metal "$ROOT/tests/metal/minecraft_host_test.m" libwebglhost.dylib -o minecraft_host_test
cp caps_host_test caps/WindowServer; cp caps_host_test caps/iconservicesagent
mkdir -p surface; cp surface_size_test surface/WindowServer
SIMHOST="caps/SimMetalHost (Malum Test: render-server)" # CoreSimulator's service name pattern
cp sim_host_test "$SIMHOST"
failed=0
run() {
    local name="$1" log
    shift
    log="$name.log"
    if "$@" > "$log" 2>&1 && grep -q PASSED "$log"; then
        echo "PASS $name"
    else
        echo "FAIL $name"
        tail -10 "$log"
        failed=1
    fi
}
for t in bundle_host_test texture_bindings inline_data layer_caps_test ycc2p_ivars deferred_test ws_fn_test mip_host_test cs_honest_test fill_host_test copy_host_test tile_host_test ws_air_host_test swz_host_test tt_host_test ms_host_test lay_host_test blitall_host_test smp_host_test vis_host_test vst_host_test par_host_test bar_host_test p3_host_test p4_host_test sim_host_test surface_size_test lifetime_host_test; do run $t ./$t "$B"; done
run surfuse_app ./surfuse_host_test "$B" app
run surfuse_ws ./surfuse/WindowServer "$B" ws
run surface_size_ws ./surface/WindowServer "$B"
run caps_app ./caps_host_test "$B"
run caps_ws ./caps/WindowServer "$B"
run caps_isa ./caps/iconservicesagent "$B"
run sim_metal_host "./$SIMHOST" "$B"
run webgl ./webgl_host_test "$B"
run minecraft ./minecraft_host_test "$B"
stitch_input="$INPUTS/tests/fisheye_coreimage.ci.metal"
if [[ -f "$stitch_input" ]]; then
    run stitch ./stitch_refl_test "$B" "$stitch_input"
else
    echo "SKIP stitch: no $stitch_input. It is a Core Image stitchable shader you provide (malum-metal/README.md)"
fi
exit "$failed"
