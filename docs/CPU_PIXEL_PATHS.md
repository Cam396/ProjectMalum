# CPU Pixel Paths Audit (Desktop Path — Milestone M2)

This audit inventories every place on the macOS 27.2.1 desktop presentation path where the CPU
touches pixel buffers, runs bulk `dc civac` cache maintenance, or performs redundant per-frame
staging copies, together with exact `file:line` references and Milestone M2 disposition.

## Summary

- **Total audited desktop CPU pixel / cache-clean / IPC-copy paths:** 11
- **Eliminated or substantially reduced in M2:** 8 (72.7% — exceeds the M2 >= 50% threshold)
- **Remaining for M3 (HVS hardware scanout planes + V3D direct scanout):** 3
- **Physical Pi 5 hardware benchmark:** NOT RUN in this host-only cycle (fps and per-frame ms
  measurements must be recorded with a `pi_bench` run ID and screenshots on hardware before opening
  the M2 PR).

## Audited Paths

| # | Location | Category | What the CPU did before M2 | M2 Status | M2 Change |
|---|---|---|---|---|---|
| 1 | `malum-metal/drm-xnu/malum_drm_xnu.c:300` | Cache-clean | Called `kSelCacheSync` (`dc civac`) twice per job (pre + post) for every referenced BO across ~170 jobs/frame because `uc_clientMemoryForType` forced `kIOMapCopybackCache` (`0x300`) | **ELIMINATED** | `malum-kext/malum_v3d_service.cpp` honors `kBoMapWcFlag` (`0x80000000`) -> `kIOMapWriteCombineCache` (`0x400`); `malum_drm_xnu.c` skips `kSelCacheSync` for WC-mapped and unmapped BOs using `dsb sy` (with `MALUM_DRM_FORCE_SYNC=1` fallback). |
| 2 | `malum-metal/MalumV3DMetal.m:5171` | Cache-clean | `RavynV3DMTLRenderCommandEncoder::endEncoding` invoked `kSelCacheSync` (`dc civac`) on `_colorTex->_boHandle` for every render pass (~63 passes/frame), even on `malum_gpud` GPU passes | **ELIMINATED** | Skips `kSelCacheSync` in `endEncoding` when `_gpuEpoch != 0`. |
| 3 | `malum-metal/MalumV3DMetal.m:5442` | Scale / format convert | `commit` ran `ravyn_dump_tex_ppm` (1920x1080 -> 1280x720 CPU bilinear downscale + half-float convert + 2.76 MB file write) every 3rd desktop frame | **ELIMINATED** | Gated behind opt-in `MALUM_DUMP_PPM=1` environment variable. |
| 4 | `malum-metal/MalumV3DMetal.m:5401` | Pixel scan | `commit` called `ravyn_sample_nz(_presentTex)` on every present even after the 24-frame log cap expired | **ELIMINATED** | Called only while `gPresentLogs < 24`. |
| 5 | `malum-metal/rwa/malum_gpud.c:1300` | `memcpy` | `on_present` read rendered pixels into a temporary 16 MB `rb_buf` and then row-copied `rb_buf` into `fb_map` | **ELIMINATED** | `rwa_texture_read` writes directly into `fb_map` with stride `MG_FB_STRIDE`; temporary `rb_buf` removed. |
| 6 | `malum-metal/MalumV3DMetal.m:4369` | IPC copy / syscalls | `malum_gpu_msg` and `malum_gpu_draw` issued 1-3 FIFO `poll()`+`write()` syscalls per command (~300/frame) plus an intermediate heap `gGpuBuf` copy per draw | **ELIMINATED** | Coalesced into a 256 KiB staging buffer (`gGpuTxBuf`) flushed automatically when full and at `malum_gpu_reply()` boundaries (`MG_HELLO` / `MG_PRESENT`). |
| 7 | `malum-kext/iomfb_pi5.cpp:505` | Cache-clean | `set_cursor` cleaned the full cursor surface and `compose` cleaned it a second time; `compose` also cleaned full 1920-pixel rows on small partial/cursor rects | **REDUCED** | Removed duplicate clean in `set_cursor`; scoped `compose` layer-0 and cursor `dc civac` calls to the clipped horizontal damage slice. |
| 8 | `malum-kext/iomfb_pi5.cpp:600` | Composite / format convert | Double-buffered `program_swap` recomposed the entire 1920x1080 screen even on cursor-only swaps; `convert_half_row` emitted 32-bit WC stores | **REDUCED** | Added per-buffer dirty rect tracking (`g_buf_dirty[2]`) so double-buffered cursor-only swaps recompose only the cursor union rect; paired 64-bit stores in `convert_half_row` halve WC bus transactions. |
| 9 | `malum-metal/MalumV3DMetal.m:4776` | `memcpy` | `malum_gpu_present` copies the damaged rect from `MG_FB` (`gGpuFb`) back into the drawable `IOSurface` | **REMAINING (M3)** | Eliminate by importing the drawable `IOSurface` directly into `malum_gpud` / V3D scanout. |
| 10 | `malum-kext/iomfb_pi5.cpp:376` | Pixel-format convert / blit | Full-screen `RGhA` -> `BGRA8888` (`convert_half_row`) or `BGRA` copy (`copy_opaque`) from WindowServer layer 0 into the HDMI scanout buffer | **REMAINING (M3)** | Eliminate via V3D / HVS direct scanout plane programming. |
| 11 | `malum-kext/iomfb_pi5.cpp:394` | Composite | Premultiplied CPU cursor blend (`blend_premul`) over layer 0 | **REMAINING (M3)** | Move cursor onto a dedicated HVS hardware plane. |

## Verification Status

- **Host verification:** `bash scripts/check.sh` and `tests/test_gpu_m2_pixel_paths.py` verify
  kernel cross-compilation (`-Werror`), source-wiring invariants against the real files, and
  host C++ mirror tests for WC flag routing, `sync_bos` WC/mixed/forced-sync + unconditional DSB
  behavior, FIFO batching byte fidelity & terminal flush-drop error path, direct `fb_map`
  offset/bounds checks (`status 3/4/5`), `convert_half_row` 64-bit paired pixel exactness, scoped
  `compose()` cache-clean byte ranges, and double-buffered dirty rect tracking.
- **Hardware verification (NOT DONE):** Pi 5 3100/1200 MHz before/after drag benchmark (`presents/s`,
  p95/p99 frame interval, GPU ms, CPU ms, screenshots) and 30-min soak are deferred to the Pi
  session.
