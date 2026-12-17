# GPU Pipeline Warm-Up Cache (`perf/pipeline-cache`)

## Where the ~49 s boot warm-up goes

At boot, `malum_gpud` loads the CoreAnimation desktop manifest (`malum-metal/rwa/manifests/26B131-desk.txt`, 137 specs / 155 pipelines plus 4 SkyLight pipelines) and warms every pipeline on `pipeline_worker()`. Each pipeline passes through four stages:

1. **AIR -> NIR translation (`air_to_nir_kept`, `times_ms[0..1]`)** — Parses LLVM/AIR bitcode, applies function constants, and lowers AIR to NIR for fragment and vertex stages. Previously:
   - Only kept in an in-memory 32-entry ring buffer (`TRANSLATION_CACHE = 32`), which thrashed on a 137-spec manifest and started empty on every boot.
   - `rwa_module_textures()` bypassed `air_to_nir_kept()` and called `air_to_nir()` directly, re-translating every fragment shader a second time right after `rwa_render_create()`.
2. **Stage linking (`times_ms[2]`)** — Links VS outputs to FS inputs in NIR.
3. **V3D uncompiled shader creation (`make_stage_cso` -> `v3d_uncompiled_shader_create`, `times_ms[3..4]`)** — Runs `finalize_for_gallium()`, NIR lowering (`nir_lower_io`, `nir_normalize_cubemap_coords`, `nir_lower_load_const_to_scalar`, `v3d_nir_lower_uniform_offset_to_bytes`, `v3d_nir_lower_textures`), `v3d_optimize_nir()`, and `nir_serialize()` to compute `so->blake3`. Mesa's `v3d_disk_cache` previously cached only the final QPU binary (`v3d_compiled_shader`) at draw time, so every boot still ran `v3d_optimize_nir()` from scratch on every unique stage.
4. **QPU compilation (`v3d_disk_cache_retrieve` / `store`)** — Already persisted in `MESA_SHADER_CACHE_DIR` (`/private/var/malum/shader_cache`), keyed by `(v3d_key, so->blake3)` plus the binary's Mach-O `LC_UUID` (`mesa-patches/0004-v3d-handle-macho-shader-cache-build-id.patch`).

## Persistent 3-layer cache design

This branch adds persistent on-disk caching for the three missing warm-up stages, all keyed by shader content hash plus compiler/build identity:

1. **Standalone cache engine (`malum-metal/rwa/malum_pipe_cache.{h,c}`)**
   - Format `MPC1` (64-byte header with magic, version, payload length, IEEE CRC32, full 32-byte SHA-256 key, and 16-byte compiler-ID prefix).
   - **Compiler/build fingerprint**: automatically hashes the running executable's Mach-O `LC_UUID` on macOS (or ELF `NT_GNU_BUILD_ID` on Linux) together with the driver/device name (`rwa_device_name(dev)`). Because `malum_gpud` statically links both `libmalum_rwa.a` and Mesa `libv3d.a`, any rebuild of the AIR translator, Mesa, or `malum_gpud` produces a new UUID and automatically invalidates stale entries.
   - **Crash-safe writes**: atomic write to `<entry>.tmp.<pid>.<seq>` followed by `rename()`. Corrupt or truncated entries fail header/CRC validation, are unlinked, and fall back to a clean miss.
   - **Default path**: `/private/var/malum/pipeline_cache` on macOS (override with `MALUM_PIPELINE_CACHE_DIR`; disable with `MALUM_PIPELINE_CACHE_DISABLE=1` for cold-vs-warm A/B runs).

2. **Persistent AIR -> NIR cache (`malum-metal/rwa/patches/0007-air-persistent-cache.patch`)**
   - Bumps `TRANSLATION_CACHE` from 32 to 256 so the 137-spec manifest never evicts during warm-up.
   - Normalizes `sample_count == 0` to `1` in the translation key and routes `rwa_module_textures()` through `air_to_nir_kept()`.
   - Serializes `(nir_shader, air_shader_info)` into `MPC_NS_AIR_NIR` using an ASLR-free key (bitcode, entry, function constants, linked functions, `library_wrapper`, `sample_count`, `stage_in`). Warm boots deserialize directly via `nir_deserialize()`.

3. **Persistent V3D uncompiled-NIR cache (`malum-metal/drm-xnu/mesa-patches/0006-v3d-disk-cache-uncompiled-nir.patch`)**
   - In `v3d_uncompiled_shader_create()`, hashes `"v3d_uncompiled_nir_v1"` + input NIR into `screen->disk_cache` (already keyed by Mach-O `LC_UUID` + `v3d_mesa_debug`).
   - On hit, restores `(so->blake3, optimized_nir)` via `nir_deserialize()`, skipping `v3d_optimize_nir()` and all V3D NIR lowering passes.

4. **Daemon texture-declaration cache & warm-up profiling (`malum-metal/rwa/malum_gpud.c`)**
   - Caches `rwa_module_textures()` results per `struct spec` in memory and in `MPC_NS_TEX_DECL`.
   - Accumulates `rwa_render_times()` across all warmed pipelines and prints a single breakdown line when warm-up finishes:
     `warmed N pipelines (R refused) in X.X s [fs_air=... vs_air=... link=... fs_cso=... vs_cso=... tex=... | cache air_nir=H/M tex=MEM/DISK/MISS]`.

## Host verification results (x86-64 Linux + arm64 macOS cross-build)

- **arm64 macOS cross-compile**:
  - `0006-v3d-disk-cache-uncompiled-nir.patch` applied to Mesa `v3d_program.c` and compiled cleanly (`v3d_program.o`, 268 KiB).
  - `build_rwa_macos.sh` applied `0002..0007` and linked `libmalum_rwa.a` (2.8 MiB), `rwa_smoke`, and `malum_gpud` (5.9 MiB).
- **Host manifest replay benchmark** (`26B131-desk.txt`, 155 pipelines, 111 unique AIR->NIR translations on `llvmpipe`):
  - Cold run (empty cache): `2390.3 ms` (`fs_air=119.0 ms`, `air_nir_cache=0 hit / 111 miss / 111 store`, `980 KiB` on disk).
  - Warm run (fresh process): `483.3 ms` (**4.95x faster**, **-79.8% total**, `fs_air=13.8 ms` = **8.6x faster**, `air_nir_cache=111 hit / 0 miss`).
  - Disabled run (`MALUM_PIPELINE_CACHE_DISABLE=1`): `2330.7 ms`.
- **Unit tests**: `tests/test_pipeline_cache.py` exercises round-trip persistence, namespace isolation, shader-hash invalidation, compiler-ID invalidation, bit-flip and truncation corruption eviction, and `MALUM_PIPELINE_CACHE_DISABLE=1`.

## Coordination with Jeff Geerling's branches

No changes were made to or depended upon from `pr/gpu-texture-gen`, `pr/gpu-shm-transport`, `pr/gpud-batch-draws`, or `pr/mac-gpud-loop`. The pipeline cache is self-contained inside `malum_pipe_cache.{h,c}`, the RWA/Mesa patches, and `malum_gpud.c`'s warm-up path.

## Remaining Pi 5 bench verification (integrator)

1. Rebuild Mesa (`build_mesa_macos.sh`, picking up patch `0006`) and `malum_gpud` (`build_rwa_macos.sh`, picking up patch `0007` and `malum_pipe_cache.c`) and stage the new `malum_gpud` binary on the Pi 5 image.
2. **Cold boot**: clear `/private/var/malum/pipeline_cache` and `/private/var/malum/shader_cache`, boot to desktop, and record the `warmed ... pipelines ... [fs_air=... vs_air=... link=... fs_cso=... vs_cso=... tex=...]` line from `malum_gpud`'s log plus disk usage (`du -sh /private/var/malum/{pipeline_cache,shader_cache}`).
3. **Warm boot**: reboot without clearing caches, boot to desktop, and record the same `warmed ...` line (verifying `air_nir` and `tex` disk hits and the wall-clock drop from ~49 s).
4. **Invalidation check**: verify that a rebuilt `malum_gpud` (new Mach-O `LC_UUID`) logs a different `compiler` hex prefix and cleanly misses/repopulates without crash or visual regression.
