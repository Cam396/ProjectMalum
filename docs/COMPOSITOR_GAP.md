# WindowServer Compositor Shader Gap (`mfws*` Exclusion)

## 1. Excluded Files

Per Project Malum's MIT licensing and provenance rules, the following Pectin files are **strictly excluded** from this repository:

- `graphics/compositor/mfws.c`
- `graphics/compositor/mfws.h`
- `graphics/compositor/mfws_glue.inc`
- `graphics/compositor/mfws_hdr_backdrop.inc`
- `graphics/compositor/hdr_backdrop_match.h`
- `graphics/compositor/fragment_blend.h`
- `graphics/compiler/mfcs_copy_bytes_air.h`
- `graphics/compiler/mfcs_fill_buffer_air.h`
- `graphics/compiler/mfcs_mip_air.h`
- `graphics/compiler/mfcs_mip3d_air.h`
- `tests/graphics/mfcs/qcrp_pi_constants.txt`

The only file taken from `graphics/compositor/` is `stage_damage.inc` (ported as `malum-metal/v3d/stage_damage.h`), which is an original 128x64 tile damage tracker containing zero Apple shader logic.

## 2. What the Gap Is

Malum's current GPU-accelerated desktop path (`wip/gpu-desktop` -> `malum_gpud` + Mesa Gallium V3D) replays WindowServer draws via the RWA manifest and `malum_gpud`. In Pectin, `graphics/metal/device.m` bypasses a separate daemon by routing WindowServer compositing draws directly to `libmfv3d` through `mfws.c`, which synthesizes NIR fragment/compute shaders matching macOS QuartzCore's internal UberShader opcodes (color matrix, backdrop capture, multi-tap blur, Liquid Glass SDF rims, 17-bit fixed-point HDR backdrop truncation, and custom blend equations).

Without `mfws*`:
- Kernel V3D improvements (uAPI v2 async queue, BO pinning, recovery, arena/page-table/address-index) and standalone Metal/V3D helpers work immediately, and Malum's existing `malum_gpud` desktop path continues operating normally.
- Direct in-process WindowServer GPU compositing inside `RavynV3DMetal.bundle` cannot replace `malum_gpud` until either (a) arbitrary AIR -> NIR compilation handles WindowServer's live Metal shaders at runtime without pre-captured Apple constants or reverse-engineered opcodes, or (b) a clean-room compositor shader set is specified and implemented from standard graphics algorithms.

## 3. Clean-Room Specification Requirements

If a clean-room in-process compositor backend is built later (without referencing `mfws*`), its specification should define only standard, non-Apple-derived rendering primitives:

1. **Textured & Colored Quads**: Affine-transformed 2D vertex pass + fragment sampling (`BGRA8`, `RGBA8`, `RGBA16F`, `A8` mask) with standard Porter-Duff source-over / premultiplied-alpha blending.
2. **Clip & Mask Compositing**: Rectangular scissor clipping, alpha-mask multiplication (`src * mask.a`), and rounded-rectangle analytical signed-distance clipping.
3. **Separable Blur & Downsample**: Standard 2-pass horizontal/vertical Gaussian blur and box/bilinear 2x/4x downsample kernels over `RGBA16F` or `BGRA8` offscreen targets.
4. **Color-Space & Matrix Transforms**: Standard 4x4 affine color matrix + clamping and sRGB/linear transfer functions.
5. **Scanout Conversion**: `RGBA16F` -> `BGRA8` scanout pass driven by the MIT-clean 128x64 tile damage tracker (`malum-metal/v3d/stage_damage.h`).
6. **Blit/Mip Compute Kernels**: Clean-room NIR builders (or build-time-compiled open-source `.metal` sources) for buffer copy, buffer fill, and 2D/3D mipmap generation, replacing any precompiled `*_air.h` blobs.
