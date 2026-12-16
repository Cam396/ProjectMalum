# Pectin Round 2 — Track 2: GPU & Metal File Map

This map catalogs every GPU, Metal, compiler, V3D, compositor, and Mesa patch file in Pectin (`60541f9`) against Project Malum (`wip/pectin-next` / `wip/gpu-desktop`), with provenance/license status and adoption verdicts (**take / merge / skip / exclude**).

## 1. Compatibility Plug-in vs. `PectinMetal` Clarification

Pectin's README notes that its verified desktop results use the "compatibility graphics plug-in" while the default `PectinMetal` build still needs hardware verification. Inspecting `graphics/metal/build.py` and `docs/runtime.md`:

- **`PROFILE=compat` (`PECTIN_PROFILE=compat`)** builds **`RavynV3DMetal.bundle`** (`CFBundleIdentifier: com.ravynos.RavynV3DMetal`, `NSPrincipalClass: RavynV3DMTLDevice`). This is the plug-in identity that actually produced Pectin's verified dual-HDMI desktop, Metal, and Safari results (`docs/runtime.md`).
- **`PROFILE=pectin` (default)** builds **`PectinMetal.bundle`** (`CFBundleIdentifier: io.github.cosmo.pectin.driver.Metal`, `NSPrincipalClass: PectinV3DDevice`), which compiles the exact same `graphics/metal/device.m` + `libmfv3d.a` + `libair2nir.a` + `libpectin_mesa.a` stack under the renamed bundle/class identity.
- Malum's kernel service (`malum-kext/malum_v3d_service.cpp`) already advertises `MetalPluginName = RavynV3DMetal` and `MetalPluginClassName = RavynV3DMTLDevice`, matching the verified `compat` identity.

## 2. Overlap with Open Malum GPU Work

- **`wip/gpu-desktop` & `malum_gpud` (`malum-metal/rwa/malum_gpud.c`, `malum_gpu_proto.h`)**: Uses the FIFO/SHM daemon path (`MG_REQ` / `MG_REP` / `MG_FB`) and kernel V3D selectors `0..11`. All existing selectors `0..11` remain ABI-compatible so `malum_gpud`, `RavynV3DMetal`, and Jeff's open PRs (`pr/gpud-job-stats`, `pr/gpu-texture-gen`, `pr/gpu-shm-transport`, `pr/gpud-batch-draws`, `pr/mac-gpud-loop`) continue working without conflict.
- **`pr/gpud-job-stats` findings**: On Malum's current `malum_gpud` path, draws to one target already share a V3D job (~40 ms GPU, ~20 ms cache maintenance, 60-80 ms idle waiting on WindowServer). Porting Pectin's kernel uAPI v2 async queue selectors (`12..15`, `22`) with per-job BO handle pinning and kernel cache-sync directly addresses the cache-maintenance and synchronous submission overhead without disturbing `malum_gpud`.

## 3. File-by-File Mapping

### A. Kernel V3D Driver (`drivers/gpu/` -> `malum-kext/`)

| Pectin File | Malum Counterpart | Provenance / License | Verdict | Reason |
| --- | --- | --- | --- | --- |
| `drivers/gpu/jobs.h` | `malum-kext/v3d71_hw.hpp` structs | Malum-derived / Original (MIT) | **take** | Shared ABI wire records with `static_assert` layout checks and `v3d_disjoint_jobs` |
| `drivers/gpu/page_arena.hpp` | Linear VA bump in `v3d71_hw.cpp` | Original (MIT) | **take** | First-fit 64 KiB coalescing GPU VA arena with 4 GiB high-water guard |
| `drivers/gpu/page_table.hpp` | Inline PTE loop in `v3d71_hw.cpp` | Original (MIT) | **take** | 4 KiB 1-level V3D MMU populator with physical continuity check and rollback |
| `drivers/gpu/address_index.hpp` | Linear BO scan in `v3d71_hw.cpp` | Original (MIT) | **take** | O(1) GPU VA -> BO slot resolver and `command_spans` BCL/RCL/tile validator |
| `drivers/gpu/completion.hpp` | None | Original (MIT) | **take** | Exception-ring `CompletionHistory` (successful frames never evict failures) |
| `drivers/gpu/recovery.hpp` | Inline reset in `v3d71_hw.cpp` | Original (MIT) | **take** | SMS power/reset transition, atomic `MappingChanges` flush, `Recovery` backoff, `TileOverflow` quarantine |
| `drivers/gpu/diagnostics.hpp` | Inline self-test in `v3d71_hw.cpp` | Original (MIT) | **take** | Freestanding TFU copy & CSD compute self-test timing and GFLOP/s plausibility |
| `drivers/gpu/display_mapping.hpp` | Inline FB VA cache in `v3d71_hw.cpp` | Original (MIT) | **take** | Cached physical-to-GPU-VA display mapping helper |
| `drivers/gpu/conversion.hpp` | None | Original (MIT) | **take** | BGRA/RGhA scanout conversion lookup helper |
| `drivers/gpu/service_class.hpp` | Manual vtable setup in `malum_v3d_service.cpp` | Original (MIT) | **take** | `ServiceClass<Bytes>` + one-time `Publication` for leak-free IOUserClient open |
| `drivers/gpu/submission.hpp` | Per-selector boilerplate in `malum_v3d_service.cpp` | Original (MIT) | **take** | Type-safe `submit()` and `publish_buffer()` wrappers (using own `is_same` trait) |
| `drivers/gpu/v3d71_hw.{hpp,cpp}` | `malum-kext/v3d71_hw.{hpp,cpp}` | Malum-derived (MIT) | **merge** | Wire helpers, `PerfStats`, and uAPI v2 queue API (`submit_cl_v2`, `submit_csd_v2`, `submit_tfu_v2`, `wait_seqno`, `query_queue`, `quiesce_owner`); omit HEVC `codec_pin` and dual-HDMI scanout hooks |
| `drivers/gpu/v3d_service.{hpp,cpp}` | `malum-kext/malum_v3d_service.{hpp,cpp}` | Malum-derived (MIT) | **merge** | Wire `ServiceClass`, `Publication`, `submit`, `publish_buffer`, and selectors `12..15`, `22`; keep selectors `0..11` unchanged; exclude HEVC selectors `32..37` |

### B. Userspace V3D Driver (`graphics/v3d/` -> `malum-metal/v3d/`)

| Pectin File | Malum Counterpart | Provenance / License | Verdict | Reason |
| --- | --- | --- | --- | --- |
| `graphics/v3d/grid.h` | None | Original (MIT) | **take** | Standalone C99 V3D 7.1 supertile grid calculator (host-testable) |
| `graphics/v3d/nir_options.h` | `malum-air2v3d/src/v3d_backend.cpp` | Mesa-modelled / Malum-derived (MIT) | **take** | V3D 7.1 NIR options with byte-dot/packing flags; retains Mesa MIT notice |
| `graphics/v3d/mfv3d_{cl.h,job.c,device.c,iokit.c,iokit.h,offline.c,offline.h,shader.c}`, `mfv3d.h` | `malum-metal/drm-xnu/` + `malum-metal/v3d71_hw_engine.h` | Original + Mesa-modelled (MIT) | **skip (defer to macOS build stage)** | Depends on macOS IOKit + Homebrew Mesa 26.3.2 static build (`libpectin_mesa.a`); requires macOS host + Pi bench to wire end-to-end |

### C. AIR -> NIR Compiler & Mesa Patches (`graphics/compiler/`, `third_party/mesa/`)

| Pectin File | Malum Counterpart | Provenance / License | Verdict | Reason |
| --- | --- | --- | --- | --- |
| `third_party/mesa/patches/{byte-dot,register-pressure,render}.patch` | `malum-metal/drm-xnu/mesa-patches/` | Mesa 26.3.2 patches (MIT) | **take** | Bound register allocation pressure, fold byte-dot reductions, fix TLB multi-RT reads on V3D 7.1 |
| `third_party/mesa/compat/include/pectin_packed_dot.h` | None | Original (MIT) | **take** | Required companion header for `byte-dot.patch` |
| `graphics/compiler/mfcs_{copy_bytes,fill_buffer,mip,mip3d}_air.h` | None | **Apple Metal compiler AIR bitcode** | **EXCLUDE** | Proprietary Apple toolchain output; forbidden under MIT rules |
| `graphics/compiler/{air2nir*,air_stitch*,mfcs.{c,h},mfcs_*.metal,mfcs_zstd_stubs.c,texel_fetch.h,texture_access.h}` | `malum-air2v3d/` | Original (MIT) | **skip (defer to LLVM/Mesa integration)** | Requires LLVM 23 C/C++ API + Mesa 26.3.2 NIR headers and decoupling `mfcs.c` from excluded `mfcs_*_air.h` |

### D. Metal Plug-in & Tools (`graphics/metal/`, `tools/graphics/`)

| Pectin File | Malum Counterpart | Provenance / License | Verdict | Reason |
| --- | --- | --- | --- | --- |
| `graphics/metal/pixels.h` | Inline pixel helpers in `MalumV3DMetal.m` | Original (MIT) | **take** | Standalone C99 pixel format BPP, RGBA16F/XR10/BGRA conversion, and bilinear lerp helpers |
| `graphics/metal/integral.h` | None | Original (MIT) | **take** | Standalone SIMD integral-image builder for RGBA16F/BGRA surfaces |
| `tools/graphics/metallib.py` | `malum-metal/air/` | Original (MIT, cross-checked against YuAo/MetalLibraryArchive MIT) | **take** | Pure Python offline `.metallib` (MTLB / fat Mach-O) parser and bitcode extractor |
| `tools/graphics/gpu_test/gpu_test.c` | `malum-metal/pi5v3d_rcl_test.c`, `pi5gpu.c` | Original (MIT) | **skip (needs `libmfv3d` + Mesa NIR on macOS/Pi)** | Depends on `mfv3d.h` + Mesa NIR builder; Pi hardware bench required |
| `graphics/metal/device.m`, `build.py`, `encoder/*`, `renderer/*`, `shaders/*` | `malum-metal/MalumV3DMetal.m`, `build_malum_metal.py` | Malum-derived + Original (MIT) | **skip (defer until compositor gap resolved)** | `device.m` calls excluded `mfws*` compositor shaders; keep Malum's `MalumV3DMetal.m` + `malum_gpud` working |

### E. Compositor (`graphics/compositor/`)

| Pectin File | Malum Counterpart | Provenance / License | Verdict | Reason |
| --- | --- | --- | --- | --- |
| `graphics/compositor/stage_damage.inc` | None | Original (MIT) | **take** | Pure C 128x64 tile damage tracker for RGBA16F -> BGRA8 scanout conversion (no Apple shader logic) |
| `graphics/compositor/mfws.c`, `mfws.h`, `mfws_glue.inc`, `mfws_hdr_backdrop.inc`, `hdr_backdrop_match.h`, `fragment_blend.h` | None (`malum_gpud` uses RWA manifest) | **Reverse-engineered Apple QuartzCore shaders** | **EXCLUDE** | Explicitly excluded; see `docs/COMPOSITOR_GAP.md` |
| `tests/graphics/mfcs/qcrp_pi_constants.txt` | None | **Apple QuartzCore runtime capture** | **EXCLUDE** | Captured Apple specialization constants; forbidden |

## 4. Verification Status

- **Host verification (`scripts/check.sh`)**: Verified on Linux host (Python/C++20 unit tests, EL2 build, freestanding `malum-kext` compile-only check, `ruff`, `clang-format`, and `audit_repo.py`).
- **Pi hardware bench**: Pending (this branch is host-verified only; no Pi bench run executed yet).
