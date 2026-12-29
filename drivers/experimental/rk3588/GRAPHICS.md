# Orange Pi 5 graphics

This branch has not run on a board. Neither Orange Pi kernel links these files.
There is no installable Metal bundle or HDMI output here. The host tests can run
the scheduler against a model and submit work through Panfrost to mock DRM.

## From Metal to the screen

* `metal/plugin.patch` carries the Objective-C changes against the V3D front end.
  `metal/late_completion.inc` hands completed work to a separate queue. The display
  thread waits for a swap on its own IOKit connection. On a shared connection that
  wait blocked buffer mapping and froze the desktop after login.
* `metal/air.patch` adapts the current AIR runtime in a private build copy.
  `mali_air_nir.c` maps system values and bindings for Valhall. `mali_imageblock.c`
  turns imageblock writes into stores. Missing stores broke the desktop blur.
* The Gallium worker orders render, compute and presentation jobs. The DRM shim
  translates Mesa's Panthor requests into Mali v3 IOKit calls. Metal and Mesa
  share CPU mappings so one user cannot unmap a buffer still held by the other.
* `rk3588_mali_uapi.h` describes the interface. Selectors 0x105 through 0x108 are
  unused here. The FIFO and IOSurface writer tracker order access across clients.
  The scheduler accounts for resource waits and quarantines memory after failed
  recovery. The tiler heap clears records in place to avoid a kernel stack overflow.
* `rk3588_scanout.hpp` tracks drawing and pending flips. The frame code matches a
  surface to the swap that should receive a frame-start notification. A command
  buffer finishing alone does not say that the whole picture is ready.

## Evidence from the earlier stack

The Orange Pi 5 ran macOS 27.2.1 (26B131) with kernel tree 3f2c17d8 and
plug-in tree 722b4c04. WindowServer drew a desktop. While windows moved for
180 seconds, a recorder sampled strips of the menu bar and Dock about every
4 ms. It found no broken strips or single-picture jumps in 2,075 observations.
It could miss shorter faults. The driver counted 8 unmatched flips out of 6,592.
These measurements do not establish frame rate or correct rendering elsewhere.

Earlier fault tests exposed contention between compute and redraw. Patch 0004
stops render batches reserving compute unless transform feedback needs it.
Recovery under desktop load still needs a board test. Other waits on shared
connections may delay mapping. Display sleep and wake remain unverified.

## What is missing

1. Establish a documented power, reset, interrupt and firmware path. The old
   power and MMU sequences lack clear provenance. Firmware redistribution rights
   are unknown. Reserve memory from the actual map before loading anything.
   The old fixed firmware location could overlap kernel RAM.
2. Supply address spaces, validated VM binding, quotas, CSF hardware operations
   and the accelerator service. Enforce client ownership and scanout privileges
   before dispatch. Test client death, reset and DMA quiescence before reuse.
3. Implement the display path from suitable documentation. The old HDMI PHY
   sequence and thermal tables came from GPL sources. Other HDMI setup has
   uncertain origins and fixed routing, timings and plane offsets. Read EDID,
   allocate scanout safely and connect frame-start events to the swap tracker.
4. Separate shared Metal code from V3D. The front-end patch is for porting only.
   It still calls V3D compositor, diagnostics and transfer interfaces. Supply real
   implementations or explicit errors. No dummy symbols or bundle target are
   included. Check the v3 handshake, rendering, buffer visibility and flip order
   on hardware before enabling either board.

## Build and test from the repository root

For the C++20 models alone, use Clang with address and undefined behavior sanitizers.

```sh
python3 -m unittest tests.test_rk3588_mali.TestMali.test_models
```

For the macOS tests use an Apple silicon Mac with Metal available and a checkout
path without spaces. The host build used Xcode 27.3, LLVM 23.1.8 with SPIR-V,
Meson 1.13.1 and Ninja 1.13.2. Meson's Python needs Mako, packaging and PyYAML.
Put the [Mesa 26.3.2 archive](https://archive.mesa3d.org/mesa-26.3.2.tar.xz)
in `build/downloads/` or set `MALUM_GRAPHICS_INPUTS` to its directory.
The build verifies its SHA-256. Patch 0007 is excluded because it changes cache
access after a privilege drop. Keep the [DRM license](../../../licenses/mali-drm-bsd-2-clause-patent.txt)
with any binary distribution.

```sh
export MALUM_LLVM_BIN="$(brew --prefix llvm)/bin"
export LLVM_CONFIG="$MALUM_LLVM_BIN/llvm-config"
metal=drivers/experimental/rk3588/metal
bash "$metal/build_mesa_panfrost.sh"
git apply --check "$metal/air.patch" "$metal/plugin.patch"
python3 -m unittest -v tests.test_rk3588_mali
```

The tests apply only the AIR patch to temporary sources. Without the Panfrost
build the two macOS tests skip. Board kernel builds follow the
[board instructions](../../../boards/experimental/orange-pi-5/README.md)
and cannot validate the graphics path.
