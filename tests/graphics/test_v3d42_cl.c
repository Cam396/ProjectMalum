// SPDX-License-Identifier: MIT
// Decode a clear-only pass with Mesa's 4.2 packet definitions.
#include "mfv3d_offline.h"
#include <stdlib.h>

#define __gen_user_data void
#define __gen_address_type uint32_t
#define __gen_address_offset(reloc) (*(reloc))
#define __gen_emit_reloc(cl, reloc)
#define __gen_unpack_address(cl, s, e) (__gen_unpack_uint(cl, s, e) << (31 - (e - s)))
#include "broadcom/common/v3d_macros.h"
#include "broadcom/cle/v3dx_pack.h"

#define CHECK(x)                                                                                             \
    do {                                                                                                     \
        if (!(x)) {                                                                                          \
            fprintf(stderr, "%d: %s\n", __LINE__, #x);                                                       \
            exit(1);                                                                                         \
        }                                                                                                    \
    } while (0)

int main(void) {
    static struct mf_offline gpu;
    struct mf_device dev;
    mf_offline_init(&gpu);
    CHECK(!mf_device_init(&dev, &mf_offline_ops, &gpu)); // Default fixture is 7.1.
    // Synthetic 4.2 identity, two slices of four QPUs.
    gpu.core_ident0 = (4u << 24) | 0x443356u;
    gpu.core_ident1 = (2u << 28) | (4u << 8) | (2u << 4) | 2u;
    CHECK(mf_device_init(&dev, &mf_offline_ops, &gpu));

    struct mf_rt_target rt[5] = {0};
    for (unsigned i = 0; i < 5; ++i) {
        rt[i].surf = (struct mf_surface){.bo = mf_bo_create(&dev, 16384, "color"),
                                         .width = 64,
                                         .height = 64,
                                         .stride = 256,
                                         .tiling = MF_TILING_RASTER,
                                         .format = MF_FORMAT_RGBA8_UNORM};
        CHECK(rt[i].surf.bo);
        rt[i].load = MF_LOAD_CLEAR;
        rt[i].store = true;
    }
    struct mf_job job;
    struct mf_submit_cl submit;
    CHECK(!mf_job_begin_targets(&dev, &job, NULL, rt, 5, 64, 64, 1));
    CHECK(mf_job_begin_targets(&dev, &job, NULL, rt, 4, 64, 64, 1));
    CHECK(mf_job_end(&job, &submit));
    struct V3D42_TILE_BINNING_MODE_CFG bin;
    V3D42_TILE_BINNING_MODE_CFG_unpack(job.bcl.base + job.bin_cfg_at, &bin);
    CHECK(bin.opcode == V3D42_TILE_BINNING_MODE_CFG_opcode && bin.number_of_render_targets == 4);
    CHECK(!bin.multisample_mode_4x && bin.maximum_bpp_of_all_render_targets == V3D_INTERNAL_BPP_32);
    struct V3D42_TILE_RENDERING_MODE_CFG_COMMON render;
    V3D42_TILE_RENDERING_MODE_CFG_COMMON_unpack(job.rcl.base, &render);
    CHECK(render.opcode == V3D42_TILE_RENDERING_MODE_CFG_COMMON_opcode &&
          render.number_of_render_targets == 4);
    CHECK(render.image_width_pixels == 64 && render.image_height_pixels == 64);
    mf_job_destroy(&job);
    for (unsigned i = 0; i < 5; ++i)
        mf_bo_destroy(&dev, rt[i].surf.bo);
    mf_device_finish(&dev);
    CHECK(!gpu.bo_count);
}
