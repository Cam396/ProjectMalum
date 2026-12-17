# Mesa Canary Report (Milestone M0)

## NOT DONE

| Item | Gate | Status / Reason |
|---|---|---|
| `gallium_tri` on Pi 5 | Run arm64 Mach-O `gallium_tri` on Pi 5 hardware | Not run in host-only M0 harness pass (Pi hardware not touched) |
| `gpu_test` on Pi 5 | Run `gpu_test` on Pi 5 hardware | Not run in host-only M0 harness pass (Pi hardware not touched) |
| Desktop pixel diff | Before/after desktop screenshots identical on same scene | Not run in host-only M0 harness pass (`check-screenshots` harness ready) |
| Shader compile time (Pi) | Before/after shader compile timing measured on Pi 5 | Not run in host-only M0 harness pass (`check-compile-budget` harness ready) |

## Pinned Mesa Canary Baseline

- **Pinned Mesa Canary SHA:** `5cc155866d44287fcbdc43ba73a8ee4caf8bd30b` (`27.0.0-devel`, upstream `main` HEAD at pin time)
- **Previous local baseline SHA:** `268dce7bc11e4780723a9cb0a6c2a41e1058dd4a` (`27.0.0-devel`)
- **Pin file:** `malum-metal/drm-xnu/MESA_CANARY_SHA`
- **Reproducible build entrypoint:** `scripts/build_mesa.sh --sha 5cc155866d44287fcbdc43ba73a8ee4caf8bd30b`
- **Policy:** Always pin an exact 40-character commit SHA; floating refs (`main`, `HEAD`) are rejected. See `docs/MESA_BUMP.md`.

## Patch Series Audit on `5cc155866d44287fcbdc43ba73a8ee4caf8bd30b`

All five Project Malum patches (one per concern) were verified with `git apply --check` and full arm64 macOS cross-compilation against `5cc155866d44287fcbdc43ba73a8ee4caf8bd30b`:

| Patch | Concern | Status on Canary | Notes |
|---|---|---|---|
| `0001-v3d-macos-map-bos-through-libdrm-xnu.patch` | `libdrm-xnu` / XNU winsys | Kept (clean apply) | Routes `v3d_bufmgr.c` `mmap`/`munmap` to `malum_drm_mmap`/`malum_drm_munmap` on `__APPLE__`. |
| `0002-meson-libdrm-xnu-for-v3d-on-darwin.patch` | Build glue | Kept (clean apply) | Enables `libdrm` lookup and `with_gfx_compute` for `darwin` + `with_gallium_v3d` in `meson.build`. |
| `0003-v3d-gallium-separate-texture-sampler.patch` | V3D driver + Metal->NIR | Kept (clean apply) | Decouples texture view and sampler slot indexing in `v3d_compiler.h` / Gallium V3D for Metal shaders. |
| `0004-v3d-handle-macho-shader-cache-build-id.patch` | V3D shader disk cache | Kept (clean apply) | Handles 16-byte Mach-O UUID build IDs safely in `v3d_disk_cache.c` without asserting ELF hash length. |
| `0005-v3d-speed-up-large-shader-compilation.patch` | V3D compiler & RA speedup | Kept (clean apply) | Eliminates `O(blocks * num_temps)` and `O(num_temps^2)` bottlenecks in copy-prop, liveness, and register allocation for large CoreAnimation shaders (`PRGBA_Xghfc` / `fixed_frag_lph_cpf`). |

Zero patches were made obsolete by upstream between `268dce7bc11e4780723a9cb0a6c2a41e1058dd4a` and `5cc155866d44287fcbdc43ba73a8ee4caf8bd30b`.

## Notable Upstream V3D & NIR Changes in Canary

Relevant commits present in `5cc155866d44287fcbdc43ba73a8ee4caf8bd30b`:

- `826a4e50` (`v3d: set timer resolution to 19 ns`) — accurate V3D timestamp query resolution on Pi 5 / BCM2712.
- `8482b687`, `0ff08b6e`, `0ba2a2a3`, `476a4e0a` (`nir: Maintain a list of blocks in source code order` and `cf_tree_order` traversal) — faster NIR block iteration without repeated CF-tree pointer chasing during large-shader optimization passes.
- `6084c28e` (`nir/opt_shrink_vectors: keep phi components read by if conditions`) — correctness fix for NIR vector shrinking around control flow.
- `c702d5c5` (`nir/lower_wpos_ytransform: optimize abs(ddy)`) — minor fragment-shader derivative optimization.
- `1ba8da65` (`nir: chase moves in nir_def_all_uses_ignore_sign_bit`) — cleaner algebraic optimization across moves.

## Host Cross-Build Verification

- Cross-compiled all 607 Ninja targets for `arm64-apple-macos15.0` using Clang 23.1.7 + `ld64.lld` against the local macOS SDK.
- Produced `gallium_tri`: `Mach-O 64-bit arm64 executable` (`6.2M`, `NOUNDEFS|DYLDLINK|TWOLEVEL|PIE|HAS_TLV_DESCRIPTORS`).
- Host unit tests (`tests/test_mesa_canary.py`) and `scripts/canary_m0_harness.py` verify pin enforcement, floating-ref rejection, synthetic patch application, compile-time budget checks, PPM pixel-identical screenshot checks, and M0 gate reporting.
