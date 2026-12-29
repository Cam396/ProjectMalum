/* SPDX-License-Identifier: MIT */
/* End-to-end host verification of Project Malum's unified RK3588 Mali-G610 Gallium Panfrost
 * Metal backend (mali_gallium_{formats,ctx,compute,pipeline,render}.c + mali_air_nir.c +
 * air2nir + libmalum_panfrost.a) against an in-process mock Panthor DRM backend. Groups, fences and
 * syncobjs are the driver's own (malum_drm_sync.c): only the kernel call under them is a mock.
 *
 * Usage: rk3588_mali_gallium_backend_test <vs.air> <fs_tex.air> <fs_fbfetch.air> <fs_builtins.air>
 *                                          <vs_ids.air> <cs_levels.air> <cs_block.air>
 */
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

#include "air2nir.h"
#include "compiler/nir/nir_builder.h"
#include "compiler/nir/nir_xfb_info.h"
#include "drm-uapi/panthor_drm.h"
#include "mali_air_nir.h"
#include "util/u_inlines.h"
#include "util/u_simple_shaders.h"
#include "mali_gallium_queue.h"
#include "mali_gallium_present.h"
#include "mfcs.h"
#include "panfrost/pan_context.h"
#include "rk3588_mali_uapi.h"
#include "xf86drm.h"

#include "rk3588_mali_mock_drm.h"

#include "mali_gallium_pipeline.h"
#include "mfcs_copy_bytes_air.h"
#include "mfcs_fill_buffer_air.h"
#include "mfcs_mip_air.h"
#include "mfcs_ycbcr_load_air.h"

/* What was recorded in the Gallium context without the plug-in's functions. */
static bool submit_and_wait(struct mali_ctx *ctx) {
    struct mali_job job = {0};
    mali_queue_submit(ctx, &job, NULL);
    const bool ok = mali_queue_wait(ctx, &job);
    return mali_queue_finish(ctx, &job) && ok;
}

/* Mesa patch 0008: a graphics shader keeps its NIR for more variants, but only serialized. */
static bool nir_is_packed(const void *cso) {
    const struct panfrost_uncompiled_shader *so = cso;
    return so->nir_data && so->nir_size && exec_list_is_empty(&so->nir->functions);
}

/* Transform feedback is the one thing that runs compute in a render batch. The plug-in never uses it, so
 * this goes to Gallium directly: `draws` triangles in one batch, each also captured. */
struct churn {
    struct mfrp_pipeline_desc desc;
    _Atomic bool stop;
    unsigned made;
    bool failed;
};
static void *churn_shaders(void *arg) {
    struct churn *c = arg;
    while (!atomic_load(&c->stop) && !c->failed) {
        char err[256];
        struct mfrp_pipeline *p = mfrp_pipeline_create(&c->desc, err, sizeof(err));
        c->failed = !p || atomic_load(&p->state) != 2;
        mfrp_pipeline_destroy(p);
        c->made++;
    }
    return NULL;
}

static int run_xfb(struct mali_ctx *ctx, const struct mfrp_attachment *att, unsigned draws) {
    struct pipe_context *pipe = ctx->pipe;
    nir_builder b = nir_builder_init_simple_shader(MESA_SHADER_VERTEX,
                                                   ctx->screen->nir_options[MESA_SHADER_VERTEX], "xfb");
    nir_store_output(&b, nir_imm_vec4(&b, 0.0f, 0.0f, 0.0f, 1.0f), nir_imm_int(&b, 0), .write_mask = 15u,
                     .src_type = nir_type_float32, .io_semantics.location = VARYING_SLOT_POS,
                     .io_semantics.num_slots = 1u);
    b.shader->info.io_lowered = true;
    b.shader->info.has_transform_feedback_varyings = true;
    b.shader->num_outputs = 1u;
    b.shader->xfb_info = rzalloc_size(b.shader, nir_xfb_info_size(1u));
    b.shader->xfb_info->buffers_written = b.shader->xfb_info->streams_written = 1u;
    b.shader->xfb_info->buffers[0].stride = 16u;
    b.shader->xfb_info->output_count = 1u;
    b.shader->xfb_info->outputs[0] =
        (nir_xfb_output_info){.location = VARYING_SLOT_POS, .component_mask = 15u};
    b.shader->info.xfb_stride[0] = 4u;
    nir_shader_gather_info(b.shader, nir_shader_get_entrypoint(b.shader));

    struct pipe_shader_state vs = {.type = PIPE_SHADER_IR_NIR, .ir.nir = b.shader};
    vs.stream_output.num_outputs = 1u;
    vs.stream_output.stride[0] = 4u;
    vs.stream_output.output[0].num_components = 4u;
    void *vs_cso = pipe->create_vs_state(pipe, &vs), *fs_cso = util_make_empty_fragment_shader(pipe);
    struct pipe_resource *out =
        pipe_buffer_create(ctx->screen, PIPE_BIND_STREAM_OUTPUT, PIPE_USAGE_DEFAULT, 65536u);
    struct pipe_resource *color = mali_wrap_attachment(ctx, att, 1u, 1u, NULL);
    CHECK(vs_cso && fs_cso && out && color);
    CHECK(nir_is_packed(vs_cso) && nir_is_packed(fs_cso));
    struct pipe_stream_output_target *target = pipe->create_stream_output_target(pipe, out, 0u, 65536u);
    CHECK(target != NULL);

    struct pipe_framebuffer_state fb = {
        .width = (uint16_t)att->width, .height = (uint16_t)att->height, .nr_cbufs = 1u};
    fb.cbufs[0].texture = color;
    fb.cbufs[0].format = color->format;
    const struct pipe_rasterizer_state rs = {.depth_clip_near = 1u, .depth_clip_far = 1u};
    const struct pipe_depth_stencil_alpha_state zsa = {0};
    const struct pipe_blend_state blend = {0};
    const struct cso_velems_state none = {0};
    cso_set_framebuffer(ctx->cso, &fb);
    cso_set_rasterizer(ctx->cso, &rs);
    cso_set_depth_stencil_alpha(ctx->cso, &zsa);
    cso_set_blend(ctx->cso, &blend);
    cso_set_vertex_elements(ctx->cso, &none);
    cso_set_vertex_shader_handle(ctx->cso, vs_cso);
    cso_set_fragment_shader_handle(ctx->cso, fs_cso);
    const unsigned offset = 0u;
    pipe->set_stream_output_targets(pipe, 1u, &target, &offset, MESA_PRIM_TRIANGLES);
    const struct pipe_draw_info info = {.mode = MESA_PRIM_TRIANGLES, .instance_count = 1u};
    const struct pipe_draw_start_count_bias draw = {.count = 3u};
    for (unsigned i = 0u; i < draws; ++i)
        pipe->draw_vbo(pipe, &info, 0u, NULL, &draw, 1u);
    const bool ok = submit_and_wait(ctx);

    pipe->set_stream_output_targets(pipe, 0u, NULL, NULL, MESA_PRIM_TRIANGLES);
    cso_set_vertex_shader_handle(ctx->cso, NULL);
    cso_set_fragment_shader_handle(ctx->cso, NULL);
    const struct pipe_framebuffer_state empty = {0};
    cso_set_framebuffer(ctx->cso, &empty);
    pipe->delete_vs_state(pipe, vs_cso);
    pipe->delete_fs_state(pipe, fs_cso);
    pipe->stream_output_target_destroy(pipe, target);
    pipe_resource_reference(&out, NULL);
    pipe_resource_reference(&color, NULL);
    CHECK(ok);
    return 0;
}

/* Real writes to a 2D image, or -1 if a marked imageblock write is left, which the driver would lose. */
static int image_writes(struct nir_shader *nir) {
    int writes = 0;
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_intrinsic) continue;
                const nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
                if (in->intrinsic != nir_intrinsic_image_store) continue;
                if (nir_intrinsic_image_dim(in) != GLSL_SAMPLER_DIM_2D) return -1;
                writes++;
            }
        }
    }
    return writes;
}

/* ALU instructions whose operands of open size differ in size. Panfrost gives such operands the wrong bits;
 * nir_validate would find them, but the driver library is built without it. */
static unsigned mixed_sizes(struct nir_shader *nir) {
    unsigned found = 0u;
    nir_foreach_function_impl(impl, nir) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(instr, block) {
                if (instr->type != nir_instr_type_alu) continue;
                const nir_alu_instr *alu = nir_instr_as_alu(instr);
                const nir_op_info *info = &nir_op_infos[alu->op];
                unsigned bits = 0u;
                bool mixed = false;
                for (unsigned i = 0u; i < info->num_inputs; ++i) {
                    if (nir_alu_type_get_type_size(info->input_types[i])) continue;
                    const unsigned src = nir_src_bit_size(alu->src[i].src);
                    mixed |= bits && src != bits;
                    bits = src;
                }
                if (!nir_alu_type_get_type_size(info->output_type))
                    mixed |= bits && alu->def.bit_size != bits;
                found += mixed;
            }
        }
    }
    return found;
}

static struct pipe_blit_info g_blit;
static unsigned g_blits;
static void (*g_real_blit)(struct pipe_context *, const struct pipe_blit_info *);
static void note_blit(struct pipe_context *pipe, const struct pipe_blit_info *info) {
    g_blit = *info;
    ++g_blits;
    g_real_blit(pipe, info);
}

int main(int argc, char **argv) {
    CHECK(argc == 8);
    size_t vs_sz = 0u, fs_tex_sz = 0u, fs_fb_sz = 0u, fs_bi_sz = 0u, vs_ids_sz = 0u;
    uint8_t *vs_air = read_file_all(argv[1], &vs_sz);
    uint8_t *fs_tex_air = read_file_all(argv[2], &fs_tex_sz);
    uint8_t *fs_fb_air = read_file_all(argv[3], &fs_fb_sz);
    uint8_t *fs_bi_air = read_file_all(argv[4], &fs_bi_sz);
    uint8_t *vs_ids_air = read_file_all(argv[5], &vs_ids_sz);
    size_t cs_levels_sz = 0u, cs_block_sz = 0u;
    uint8_t *cs_levels_air = read_file_all(argv[6], &cs_levels_sz);
    uint8_t *cs_block_air = read_file_all(argv[7], &cs_block_sz);
    CHECK(cs_levels_air != NULL && cs_block_air != NULL);
    CHECK(fs_bi_air != NULL && fs_bi_sz > 0u);
    CHECK(vs_ids_air != NULL && vs_ids_sz > 0u);
    CHECK(vs_air != NULL && vs_sz > 0u);
    CHECK(fs_tex_air != NULL && fs_tex_sz > 0u);
    CHECK(fs_fb_air != NULL && fs_fb_sz > 0u);

    /* 1. Format & inline constexpr sampler contract checks. */
    CHECK(mali_mtl_to_pipe_format(40u) == PIPE_FORMAT_B5G6R5_UNORM);
    CHECK(mali_mtl_to_pipe_format(41u) == PIPE_FORMAT_A1B5G5R5_UNORM);
    CHECK(mali_mtl_to_pipe_format(42u) == PIPE_FORMAT_A4B4G4R4_UNORM);
    CHECK(mali_mtl_to_pipe_format(43u) == PIPE_FORMAT_B5G5R5A1_UNORM);
    CHECK(mali_mtl_to_pipe_format(80u) == PIPE_FORMAT_B8G8R8A8_UNORM);
    CHECK(mali_mtl_to_pipe_format(115u) == PIPE_FORMAT_R16G16B16A16_FLOAT);
    CHECK(mali_mtl_to_pipe_format(260u) == PIPE_FORMAT_Z32_FLOAT_S8X24_UINT);
    CHECK(mali_mtl_to_pipe_format(9999u) == PIPE_FORMAT_NONE);
    CHECK(mali_mtl_vertex_format(31u) == PIPE_FORMAT_R32G32B32A32_FLOAT);
    CHECK(mali_mtl_vertex_format(255u) == PIPE_FORMAT_NONE);
    CHECK(mfrp_zs_pitch(1u, 2u) / 2u >= mfrp_s8_pitch(1u, 2u));
    struct mfcs_texture stencil = {.pixel_format = 253u, .width = 64u, .pitch = 64u};
    CHECK(mfcs_bind_stencil_plane(&stencil) && stencil.pixel_format == 253u);

    struct mfcs_sampler dec;
    mali_decode_inline_sampler((1ULL << 0) | (2ULL << 3) | (1ULL << 9) | (1ULL << 11) | (2ULL << 13), &dec);
    CHECK(dec.valid && dec.addr_s == MFCS_ADDR_CLAMP_EDGE && dec.addr_t == MFCS_ADDR_REPEAT);
    CHECK(dec.mag_linear && dec.min_linear && dec.mip == 2u && dec.normalized);

    /* 2. Initialize unified Gallium Panfrost backend via mock Panthor DRM fd. */
    /* A buffer written before the first GPU work must not cost the process its GPU. */
    const pid_t early = fork();
    if (early == 0) {
        mfcs_clean(1u, MALUM_MALI_BO_HANDLE_BASE + 1u, 0u, 0u, 1);
        _exit(g_drm_open && g_st.bo_syncs == 1u && mfcs_init(1u) == 1 ? 0 : 1);
    }
    int early_status = -1;
    CHECK(early > 0 && waitpid(early, &early_status, 0) == early && early_status == 0);

    CHECK(mfcs_init(0u) == 1);

    struct mali_ctx *mc = mali_ctx_get();
    const char *renderer = mc->screen->get_name(mc->screen);
    CHECK(renderer && strstr(renderer, "G610"));
    struct mfrp_attachment bad_zs = {
        .handle = 5003u, .width = 32u, .height = 32u, .pixel_format = 260u, .pitch = 256u};
    CHECK(!mali_wrap_attachment(mc, &bad_zs, 1u, 1u, NULL));
    /* RenderBox makes its pipelines before anything else needs an array type. */
    CHECK(glsl_get_length(glsl_array_type(glsl_float_type(), 3u, 0u)) == 3);
    CHECK(!mali_wrap_buffer(mc, 5001u, UINT64_MAX, true));
    struct mfcs_texture malformed = {
        .handle = 5002u, .width = 64u, .height = 8u, .pitch = 255u, .pixel_format = 80u};
    CHECK(!mali_wrap_texture_2d(mc, &malformed, NULL));
    malformed.pitch = 256u;
    malformed.levels = MFCS_MAX_LEVELS + 1;
    CHECK(!mali_wrap_texture_2d(mc, &malformed, NULL));
    malformed.levels = 1u;
    malformed.layers = 65537u;
    CHECK(!mali_wrap_texture_2d(mc, &malformed, NULL));

    /* 3. Compute pipelines (mfcs_*): fill, copy, mip (inline sampler + texture), ycbcr. */
    char err[256] = {0};
    struct mfcs_pipeline *p_fill =
        mfcs_pipeline_create(kMfcsFillAir, sizeof(kMfcsFillAir), MFCS_FILL_KERNEL, NULL, err, sizeof(err));
    CHECK(p_fill != NULL);
    CHECK(mfcs_pipeline_max_threads(p_fill) == mc->screen->compute_caps.max_threads_per_block);
    CHECK(mfcs_pipeline_most_threads(p_fill) == 256u);

    struct mfcs_bindings cb;
    memset(&cb, 0, sizeof(cb));
    uint32_t fill_params[4] = {0x12345678u, 64u, 0u, 0u};
    cb.buffers[0].handle = 1001u;
    cb.buffers[0].size = 4096u;
    cb.buffers[1].bytes = fill_params;
    cb.buffers[1].bytes_len = sizeof(fill_params);
    uint32_t tgs[3] = {1u, 1u, 1u}, tpg[3] = {64u, 1u, 1u}, grid[3] = {64u, 1u, 1u};
    CHECK(mfcs_dispatch(p_fill, &cb, tgs, tpg, grid, err, sizeof(err)) == 1);
    CHECK(g_st.run_compute >= 1u && g_st.external_wraps >= 1u);

    last_clean_len = UINT64_MAX;
    mfcs_clean(0u, MALUM_MALI_BO_HANDLE_BASE + 7u, 0x100080u, 64u, 1);
    CHECK(last_clean_len == 0u); /* no BO-relative offset available, clean entire BO */
    cb.buffers[0].handle = MALUM_MALI_BO_HANDLE_BASE + 7u;
    cb.buffers[0].alias = 9u; /* non-WindowServer encoders only fill alias */
    unsigned launched = g_st.run_compute;
    reject_wait = true;
    CHECK(!mfcs_dispatch(p_fill, &cb, tgs, tpg, grid, err, sizeof(err)));
    reject_wait = false;
    reject_clean = true;
    CHECK(!mfcs_dispatch(p_fill, &cb, tgs, tpg, grid, err, sizeof(err)));
    CHECK(g_st.run_compute == launched && g_st.surf_write_begins == g_st.surf_write_ends);
    reject_clean = false;
    reject_end = true;
    CHECK(!mfcs_dispatch(p_fill, &cb, tgs, tpg, grid, err, sizeof(err)));
    reject_end = false;

    /* Panfrost caps on Valhall are 256 threads and 65535 groups per dimension. */
    uint32_t bad_tpg[3] = {257u, 1u, 1u};
    uint32_t bad_grid[3] = {1u, 65536u, 1u};
    CHECK(!mfcs_dispatch(p_fill, &cb, bad_grid, tpg, NULL, err, sizeof(err)));
    err[0] = 0;
    CHECK(mfcs_dispatch(p_fill, &cb, tgs, bad_tpg, NULL, err, sizeof(err)) == 0 && err[0] != 0);
    /* More than 256 threads only for a kernel with registers to spare (this one), and never above 1024. */
    uint32_t big_tpg[3] = {32u, 32u, 1u}, over_tpg[3] = {64u, 32u, 1u};
    CHECK(mfcs_dispatch(p_fill, &cb, tgs, big_tpg, NULL, err, sizeof(err)) == 1);
    CHECK(!mfcs_dispatch(p_fill, &cb, tgs, over_tpg, NULL, err, sizeof(err)));
    uint32_t wrap_tpg[3] = {1u << 31, 1u << 31, 4u};
    CHECK(!mfcs_dispatch(p_fill, &cb, tgs, wrap_tpg, NULL, err, sizeof(err)));
    mfcs_pipeline_destroy(p_fill);

    struct mfcs_pipeline *copy =
        mfcs_pipeline_create(kMfcsCopyAir, sizeof(kMfcsCopyAir), MFCS_COPY_KERNEL, NULL, err, sizeof(err));
    CHECK(copy);
    memset(&cb, 0, sizeof(cb));
    uint32_t rows[8] = {0, 0, 256, 1, 256, 256, 64, 0};
    cb.buffers[0] = (struct mfcs_buffer){.handle = 1001u, .size = 4096u};
    cb.buffers[1] = (struct mfcs_buffer){.handle = 1005u, .size = 4096u};
    cb.buffers[2] = (struct mfcs_buffer){.bytes = rows, .bytes_len = sizeof(rows)};
    launched = g_st.run_compute;
    CHECK(mfcs_dispatch(copy, &cb, tgs, tpg, grid, err, sizeof(err)) == 1);
    CHECK(g_st.run_compute > launched);
    mfcs_pipeline_destroy(copy);

    struct mfcs_pipeline *ycc = mfcs_pipeline_create(kMfcsYccLoadAir, sizeof(kMfcsYccLoadAir),
                                                     MFCS_YCC_LOAD_KERNEL, NULL, err, sizeof(err));
    CHECK(ycc);
    /* One 8x8 group, 4:2:0, load every pixel. The mock checks commands only. */
    uint32_t planes[32] = {8, 8, 16, 2, 2, 2, 2, 2};
    uint32_t tile[3] = {8, 8, 1};
    cb.buffers[2] = (struct mfcs_buffer){.handle = 1006u, .size = 4096u};
    cb.buffers[3] = (struct mfcs_buffer){.bytes = planes, .bytes_len = sizeof(planes)};
    launched = g_st.run_compute;
    CHECK(mfcs_dispatch(ycc, &cb, tgs, tile, NULL, err, sizeof(err)) == 1);
    CHECK(g_st.run_compute > launched);
    mfcs_pipeline_destroy(ycc);

    /* Mip compute (2D texture + inline constexpr sampler + storage image write). */
    struct mfcs_pipeline *p_mip =
        mfcs_pipeline_create(kMfcsMipAir, sizeof(kMfcsMipAir), MFCS_MIP_KERNEL, NULL, err, sizeof(err));
    CHECK(p_mip != NULL);
    memset(&cb, 0, sizeof(cb));
    cb.textures[0] = (struct mfcs_texture){.handle = 1002u,
                                           .width = 64u,
                                           .height = 64u,
                                           .pitch = 256u,
                                           .pixel_format = 80u,
                                           .kind = MFCS_TEX_2D,
                                           .layers = 1u,
                                           .levels = 1u};
    cb.textures[1] = (struct mfcs_texture){.handle = 1003u,
                                           .width = 32u,
                                           .height = 32u,
                                           .pitch = 128u,
                                           .pixel_format = 80u,
                                           .kind = MFCS_TEX_2D,
                                           .layers = 1u,
                                           .levels = 1u};
    uint32_t mip_tgs[3] = {4u, 4u, 1u}, mip_tpg[3] = {8u, 8u, 1u};
    launched = g_st.run_compute;
    CHECK(mfcs_dispatch(p_mip, &cb, mip_tgs, mip_tpg, NULL, err, sizeof(err)) == 1);
    CHECK(g_st.run_compute > launched);
    /* Also test unaligned-pitch fallback upload/readback path. */
    cb.textures[0].handle = 1004u;
    cb.textures[0].pitch = 260u; /* non-64B aligned -> forces fallback texture */
    CHECK(mfcs_dispatch(p_mip, &cb, mip_tgs, mip_tpg, NULL, err, sizeof(err)) == 1);
    mfcs_pipeline_destroy(p_mip);
    CHECK(g_st.req_streams[REQ_COMPUTE] == g_st.run_compute && g_st.bad_requests == 0u);

    /* Poison freed heap memory so any dangling Gallium CSO pointer left bound in panfrost_context
     * (e.g. uncompiled[MESA_SHADER_COMPUTE] read by panfrost_batch_adjust_stack_size) crashes
     * deterministically on the next 3D draw. */
    void *poison[64];
    for (unsigned i = 0u; i < 64u; ++i) {
        poison[i] = malloc(512u);
        if (poison[i]) memset(poison[i], 0xDD, 512u);
    }
    for (unsigned i = 0u; i < 64u; ++i)
        free(poison[i]);

    /* 4. Graphics pipelines (mfrp_*): synchronous textured_quad + deferred fbfetch_quad. */
    struct mfrp_pipeline_desc pd;
    memset(&pd, 0, sizeof(pd));
    pd.vs_bitcode = vs_air;
    pd.vs_size = vs_sz;
    pd.vs_name = "vs_main";
    pd.fs_bitcode = fs_tex_air;
    pd.fs_size = fs_tex_sz;
    pd.fs_name = "fs_tex";
    pd.color[0] = (struct mfrp_color_desc){.pixel_format = 80u,
                                           .blend = 1u,
                                           .src_rgb = 4u,
                                           .dst_rgb = 5u,
                                           .op_rgb = 0u,
                                           .src_a = 1u,
                                           .dst_a = 5u,
                                           .op_a = 0u,
                                           .write_mask = 15u};
    pd.sample_count = 1u;
    pd.rasterization_enabled = 1u;
    pd.has_vertex_desc = 1u;
    pd.attr[0] = (struct mfrp_vertex_attr){.format = 29u, .buffer = 0u, .offset = 0u}; /* float2 pos */
    pd.attr[1] = (struct mfrp_vertex_attr){.format = 29u, .buffer = 0u, .offset = 8u}; /* float2 uv */
    pd.layout[0] = (struct mfrp_vertex_layout){.stride = 16u, .step_function = 1u, .step_rate = 1u};

    pd.sample_count = 4u;
    CHECK(!mfrp_pipeline_create(&pd, err, sizeof(err)));
    pd.sample_count = 1u;
    pd.vs_linked_count = 1u;
    CHECK(!mfrp_pipeline_create(&pd, err, sizeof(err)));
    pd.vs_linked_count = 0u;
    struct mfrp_pipeline *rp_tex = mfrp_pipeline_create(&pd, err, sizeof(err));
    CHECK(rp_tex != NULL);

    /* [[position]] and [[point_coord]] are system values on Mali, not varyings to link with the VS. */
    struct mf_air_varyings bi_vary = {0};
    struct mf_air_info bi_info;
    struct mali_air_binding_map bi_map;
    struct nir_shader *bi_nir =
        mf_air_to_nir(NULL, fs_bi_air, fs_bi_sz, "fs_builtins", NULL, &bi_vary, &bi_info, err, sizeof(err));
    CHECK(bi_nir != NULL && mali_air_prepare_nir(bi_nir, NULL, &bi_map, err, sizeof(err)));
    CHECK(bi_nir->info.inputs_read == VARYING_BIT_VAR(0));
    CHECK(BITSET_TEST(bi_nir->info.system_values_read, SYSTEM_VALUE_FRAG_COORD));
    CHECK(BITSET_TEST(bi_nir->info.system_values_read, SYSTEM_VALUE_POINT_COORD));
    ralloc_free(bi_nir);

    /* [[vertex_id]] and the other draw indices may be ushort: RenderBox's path shaders switch on them. */
    struct nir_shader *ids_nir =
        mf_air_to_nir(NULL, vs_ids_air, vs_ids_sz, "vs_ids", NULL, &bi_vary, &bi_info, err, sizeof(err));
    CHECK(ids_nir != NULL && mixed_sizes(ids_nir) == 0u);
    ralloc_free(ids_nir);

    /* Every mip level that a kernel writes has its own image: 0 and 1 by name, any of 15 at run time. */
    struct mali_air_cs_config cs_cfg = {.local_size = {8u, 8u, 1u}};
    struct nir_shader *cs_nir = mf_air_to_nir(NULL, cs_levels_air, cs_levels_sz, "cs_levels", NULL, &bi_vary,
                                              &bi_info, err, sizeof(err));
    CHECK(cs_nir != NULL && mali_air_prepare_nir(cs_nir, &cs_cfg, &bi_map, err, sizeof(err)));
    CHECK(bi_map.image_mask == 1u << 3 && bi_map.image_count == MFCS_MAX_LEVELS);
    uint32_t levels_seen = 0u;
    for (unsigned i = 0u; i < bi_map.image_count; ++i)
        if (bi_map.image[i].texture == 3u) levels_seen |= 1u << bi_map.image[i].level;
    CHECK(levels_seen == (1u << MFCS_MAX_LEVELS) - 1u);
    CHECK(image_writes(cs_nir) == 2 + MFCS_MAX_LEVELS);
    ralloc_free(cs_nir);

    /* An imageblock has memory of its own, and its slice reaches the texture, at the level asked for. */
    cs_nir = mf_air_to_nir(NULL, cs_block_air, cs_block_sz, "cs_block", NULL, &bi_vary, &bi_info, err,
                           sizeof(err));
    CHECK(cs_nir != NULL && bi_info.imageblock_pixel_bytes == 8u);
    cs_cfg = (struct mali_air_cs_config){.local_size = {16u, 16u, 1u},
                                         .imageblock = {16u, 16u},
                                         .imageblock_base = bi_info.imageblock_shared_base,
                                         .imageblock_pixel_bytes = bi_info.imageblock_pixel_bytes};
    CHECK(mali_air_prepare_nir(cs_nir, &cs_cfg, &bi_map, err, sizeof(err)));
    CHECK(image_writes(cs_nir) == 1 && bi_map.image_count == 1u);
    CHECK(bi_map.image[0].texture == 2u && bi_map.image[0].level == 1u);
    CHECK(bi_map.total_shared_bytes == bi_info.imageblock_shared_base + 16u * 16u * 8u);
    ralloc_free(cs_nir);
    cs_nir = mf_air_to_nir(NULL, cs_block_air, cs_block_sz, "cs_block", NULL, &bi_vary, &bi_info, err,
                           sizeof(err));
    cs_cfg.imageblock[0] = cs_cfg.imageblock[1] = 128u; /* 128 KiB, over the limit of a group */
    CHECK(cs_nir != NULL && !mali_air_prepare_nir(cs_nir, &cs_cfg, &bi_map, err, sizeof(err)));
    ralloc_free(cs_nir);

    /* The whole way through the driver, with a level that the texture doesn't have among them. */
    struct mfcs_pipeline *p_level =
        mfcs_pipeline_create(cs_levels_air, cs_levels_sz, "cs_levels", NULL, err, sizeof(err));
    struct mfcs_pipeline *p_block =
        mfcs_pipeline_create(cs_block_air, cs_block_sz, "cs_block", NULL, err, sizeof(err));
    CHECK(p_level != NULL && p_block != NULL);
    static const uint32_t one_level = 1u;
    memset(&cb, 0, sizeof(cb));
    cb.buffers[0].bytes = &one_level;
    cb.buffers[0].bytes_len = sizeof(one_level);
    cb.textures[2] = (struct mfcs_texture){.handle = 1003u,
                                           .width = 32u,
                                           .height = 32u,
                                           .pitch = 256u,
                                           .pixel_format = 115u,
                                           .kind = MFCS_TEX_2D,
                                           .layers = 1u,
                                           .levels = 2u,
                                           .level_offset = {0u, 8192u},
                                           .level_pitch = {256u, 128u}};
    cb.textures[3] = cb.textures[2];
    const uint32_t one_group[3] = {1u, 1u, 1u}, group8[3] = {8u, 8u, 1u}, group16[3] = {16u, 16u, 1u};
    CHECK(mfcs_dispatch(p_level, &cb, one_group, group8, NULL, err, sizeof(err)) == 1);
    CHECK(mfcs_dispatch(p_block, &cb, one_group, group16, NULL, err, sizeof(err)) == 1);
    mfcs_pipeline_destroy(p_level);
    mfcs_pipeline_destroy(p_block);
    pd.fs_bitcode = fs_bi_air;
    pd.fs_size = fs_bi_sz;
    pd.fs_name = "fs_builtins";
    struct mfrp_pipeline *rp_builtins = mfrp_pipeline_create(&pd, err, sizeof(err));
    CHECK(rp_builtins != NULL);

    /* Deferred WindowServer pipeline (background compile pool) + framebuffer fetch.
     * Pass temporary caller-owned bitcode copies and poison+free them immediately after
     * mfrp_pipeline_create() returns to prove deferred compilation owns its inputs. */
    uint8_t *tmp_vs = malloc(vs_sz), *tmp_fs = malloc(fs_fb_sz);
    CHECK(tmp_vs != NULL && tmp_fs != NULL);
    memcpy(tmp_vs, vs_air, vs_sz);
    memcpy(tmp_fs, fs_fb_air, fs_fb_sz);
    struct mfrp_pipeline_desc pd_fb = pd;
    pd_fb.vs_bitcode = tmp_vs;
    pd_fb.fs_bitcode = tmp_fs;
    pd_fb.fs_size = fs_fb_sz;
    pd_fb.fs_name = "fs_fbfetch";
    pd_fb.defer_translation = 1u;
    struct mfrp_pipeline *rp_fb = mfrp_pipeline_create(&pd_fb, err, sizeof(err));
    memset(tmp_vs, 0xAA, vs_sz);
    memset(tmp_fs, 0xAA, fs_fb_sz);
    free(tmp_vs);
    free(tmp_fs);
    CHECK(rp_fb != NULL);
    struct mfrp_draw_state probe_st;
    memset(&probe_st, 0, sizeof(probe_st));
    probe_st.pipeline = rp_fb;
    int rdy = 0;
    for (int i = 0; i < 200 && rdy == 0; ++i) {
        rdy = mfrp_draw_ready(&probe_st, err, sizeof(err));
        if (rdy == 0) usleep(5000);
    }
    CHECK(rdy == 1);
    /* A pipeline is compiled when it is made, and one that differs only in blending uses the same shaders. */
    CHECK(atomic_load(&rp_builtins->state) == 2);
    struct mfrp_pipeline_desc blended = pd;
    blended.color[0].blend = !blended.color[0].blend;
    struct mfrp_pipeline *rp_blended = mfrp_pipeline_create(&blended, err, sizeof(err));
    CHECK(rp_blended && rp_blended->fs_cso == rp_builtins->fs_cso &&
          rp_blended->vs_cso == rp_builtins->vs_cso);
    mfrp_pipeline_destroy(rp_blended);

    /* Another thread compiles and drops shaders while this one draws. */
    struct churn churn = {.desc = pd_fb};
    churn.desc.vs_bitcode = vs_air;
    churn.desc.fs_bitcode = fs_fb_air;
    churn.desc.vs_name = pd.vs_name;
    churn.desc.defer_translation = 0u;
    churn.desc.has_vertex_desc = !pd_fb.has_vertex_desc;
    pthread_t churner;
    CHECK(!pthread_create(&churner, NULL, churn_shaders, &churn));

    /* Render pass with clear + textured draw + barrier + fbfetch draw + occlusion query. */
    struct mfrp_pass_desc rpd;
    memset(&rpd, 0, sizeof(rpd));
    rpd.width = 128u;
    rpd.height = 64u;
    rpd.samples = 1u;
    rpd.color[0] = (struct mfrp_attachment){
        .pixel_format = 80u,
        .handle = 2001u,
        .width = 128u,
        .height = 64u,
        .pitch = 512u,
        .load = 2u,
        .store = 1u,
        .clear = {0.1, 0.2, 0.3, 1.0},
    };
    rpd.color[0].width--;
    CHECK(!mfrp_pass_begin(&rpd, err, sizeof(err)));
    rpd.color[0].width++;
    rpd.layers = 2;
    rpd.color[0].layer_stride = 4096u;
    CHECK(!mfrp_pass_begin(&rpd, err, sizeof(err)));
    rpd.layers = 1;
    rpd.color[0].layer_stride = 0u;
    struct mfrp_pass *pass = mfrp_pass_begin(&rpd, err, sizeof(err));
    CHECK(pass != NULL);
    /* Negative: resolve=1 without resolveTexture must fail. */
    CHECK(mfrp_pass_set_color_store(pass, 0u, 1u, 1u, err, sizeof(err)) == 0);

    uint64_t oq_counts[2] = {0, 0};
    mfrp_pass_counts(pass, oq_counts, 2u);
    CHECK(mfrp_pass_count(pass, 0u) == 1);

    const float verts[12] = {-1.0f, -1.0f, 0.0f, 1.0f, 1.0f, -1.0f, 1.0f, 1.0f, 0.0f, 1.0f, 0.5f, 0.0f};
    const float tint[4] = {1.0f, 0.5f, 0.25f, 1.0f};
    struct mfrp_draw_state ds;
    memset(&ds, 0, sizeof(ds));
    ds.pipeline = rp_tex;
    ds.viewport[2] = 128.0;
    ds.viewport[3] = 64.0;
    ds.viewport[5] = 1.0;
    ds.depth_compare = 7u;
    ds.vs.buffers[0].bytes = verts;
    ds.vs.buffers[0].bytes_len = sizeof(verts);
    ds.fs.buffers[0].bytes = tint;
    ds.fs.buffers[0].bytes_len = sizeof(tint);
    ds.fs.textures[0] = (struct mfcs_texture){.handle = 2002u,
                                              .width = 64u,
                                              .height = 64u,
                                              .pitch = 256u,
                                              .pixel_format = 80u,
                                              .kind = MFCS_TEX_2D,
                                              .layers = 1u,
                                              .levels = 1u};
    ds.fs.samplers[0] =
        (struct mfcs_sampler){.valid = 1u, .min_linear = 1u, .mag_linear = 1u, .normalized = 1u};

    struct mfrp_draw dr;
    memset(&dr, 0, sizeof(dr));
    dr.primitive = 3u;
    dr.vertex_count = 3u;
    dr.instance_count = 1u;
    uint16_t short_indices[2] = {0, 1};
    struct mfrp_draw invalid = dr;
    invalid.indexed = 1u;
    invalid.index.bytes = short_indices;
    invalid.index.bytes_len = sizeof(short_indices);
    CHECK(!mfrp_draw(pass, &ds, &invalid, err, sizeof(err)));
    struct mfrp_pass *short_pass = mfrp_pass_begin(&rpd, err, sizeof(err));
    ds.vs.buffers[0].bytes_len = sizeof(verts) - 1;
    CHECK(short_pass && mfrp_draw(short_pass, &ds, &dr, err, sizeof(err)));
    CHECK(!mfrp_pass_end(short_pass, NULL, err, sizeof(err)));
    ds.vs.buffers[0].bytes_len = sizeof(verts);
    const uint32_t idvs_before = g_st.run_idvs, fragments_before = g_st.run_fragment;
    const uint32_t tiling_before = g_st.finish_tiling, finished_before = g_st.finish_fragment;
    CHECK(mfrp_draw(pass, &ds, &dr, err, sizeof(err)) == 1);
    CHECK(mfrp_pass_barrier(pass, err, sizeof(err)) == 1);

    /* The same draw with its constants in a GPU buffer: Mesa copies UBO 0 through the CPU. */
    ds.fs.buffers[0] = (struct mfcs_buffer){.handle = 2004u, .size = 256u};
    CHECK(mfrp_draw(pass, &ds, &dr, err, sizeof(err)) == 1);
    ds.fs.buffers[0] = (struct mfcs_buffer){.bytes = tint, .bytes_len = sizeof(tint)};

    ds.pipeline = rp_builtins;
    dr.primitive = 0u;
    CHECK(mfrp_draw(pass, &ds, &dr, err, sizeof(err)) == 1);
    dr.primitive = 3u;

    ds.pipeline = rp_fb;
    CHECK(mfrp_pass_count(pass, 1u) == 1);
    CHECK(mfrp_draw(pass, &ds, &dr, err, sizeof(err)) == 1);

    uint64_t gpu_us = 0u;
    CHECK(mfrp_pass_end(pass, &gpu_us, err, sizeof(err)) == 1);
    pass = mfrp_pass_begin(&rpd, err, sizeof(err));
    CHECK(pass && mfrp_pass_count(pass, 2u));
    mfrp_pass_counts(pass, oq_counts, 2u);
    CHECK(!mfrp_pass_end(pass, &gpu_us, err, sizeof(err)));
    CHECK(g_st.tables > 0u && g_st.null_tables == 0u);
    CHECK(g_st.run_idvs >= idvs_before + 4u && g_st.run_fragment > fragments_before);
    CHECK(g_st.finish_tiling > tiling_before && g_st.finish_fragment > finished_before);

    /* The GPU has one compute iterator. A draw that asks for it stops other processes' compute work. */
    CHECK(g_st.req_streams[REQ_RENDER] >= 1u);
    CHECK(g_st.req_streams[REQ_RENDER | REQ_COMPUTE] == 0u && g_st.bad_requests == 0u);

    /* 4b. Stencil8 alone: loaded, not drawn to, and stored, so the same bytes must come back. */
    atomic_store(&churn.stop, true);
    CHECK(!pthread_join(churner, NULL) && churn.made > 0u && !churn.failed);

    {
        uint8_t *bytes = g_bos[alloc_mock_bo(4096u, true, 2050u)].mem;
        for (unsigned i = 0u; i < 4096u; ++i)
            bytes[i] = (uint8_t)(i * 7u + 3u);
        struct mfrp_pass_desc sd = {.width = 60u, .height = 32u, .samples = 1u, .layers = 1u};
        sd.stencil = (struct mfrp_attachment){.pixel_format = 253u,
                                              .handle = 2050u,
                                              .width = 60u,
                                              .height = 32u,
                                              .pitch = 64u,
                                              .load = 1u,
                                              .store = 1u};
        pass = mfrp_pass_begin(&sd, err, sizeof(err));
        CHECK(pass && mfrp_pass_end(pass, &gpu_us, err, sizeof(err)) == 1);
        struct mali_ctx *ctx = mali_ctx_get();
        bool zc = true;
        struct pipe_resource *res = mali_wrap_attachment(ctx, &sd.stencil, 1u, 1u, &zc);
        CHECK(res && !zc && mali_upload_fallback_att(ctx, res, &sd.stencil, 1u));
        /* The mock GPU copies nothing. The bytes come back because Mesa takes the same staging buffer
         * from its cache again, which it can only do once the upload has finished. */
        CHECK(submit_and_wait(ctx));
        memset(bytes, 0, 4096u);
        CHECK(mali_readback_fallback_att(ctx, res, &sd.stencil, 1u));
        for (unsigned i = 0u; i < 32u * 64u; ++i)
            CHECK(bytes[i] == (i % 64u < 60u ? (uint8_t)(i * 7u + 3u) : 0u)); /* the row padding stays */
        pipe_resource_reference(&res, NULL);
        /* Cleared and thrown away, the way RenderBox clips. */
        sd.color[0] = rpd.color[0];
        sd.width = rpd.width, sd.height = rpd.height;
        sd.stencil.width = rpd.width, sd.stencil.height = rpd.height, sd.stencil.pitch = 128u;
        sd.stencil.load = 2u, sd.stencil.store = 0u;
        pass = mfrp_pass_begin(&sd, err, sizeof(err));
        CHECK(pass && mfrp_draw(pass, &ds, &dr, err, sizeof(err)) == 1);
        CHECK(mfrp_pass_end(pass, &gpu_us, err, sizeof(err)) == 1);

        /* Clip shapes go into the stencil from a pipeline without a fragment function. It draws first in the
         * pass and again after a pipeline that has one, whose shader must not run in its place. */
        struct mfrp_pipeline_desc cd = pd;
        cd.fs_bitcode = NULL, cd.fs_size = 0u, cd.fs_name = "-";
        struct mfrp_pipeline *clip = mfrp_pipeline_create(&cd, err, sizeof(err));
        CHECK(clip != NULL);
        struct mfrp_draw_state cs = ds;
        cs.pipeline = clip;
        cs.stencil_enabled = 1u;
        cs.stencil_front.compare = 7u, cs.stencil_front.pass = 2u;
        cs.stencil_front.read_mask = cs.stencil_front.write_mask = 0xFFu;
        cs.stencil_back = cs.stencil_front;
        cs.stencil_ref_front = cs.stencil_ref_back = 1u;
        const uint32_t drawn = g_st.run_idvs;
        pass = mfrp_pass_begin(&sd, err, sizeof(err));
        CHECK(pass && mfrp_draw(pass, &cs, &dr, err, sizeof(err)) == 1);
        CHECK(mfrp_draw(pass, &ds, &dr, err, sizeof(err)) == 1);
        CHECK(mfrp_draw(pass, &cs, &dr, err, sizeof(err)) == 1);
        CHECK(mfrp_pass_end(pass, &gpu_us, err, sizeof(err)) == 1);
        CHECK(g_st.run_idvs == drawn + 3u && g_st.null_tables == 0u);
        mfrp_pipeline_destroy(clip);
    }

    /* 4c. Transform feedback does need compute, also when the stream goes on in another chunk (4096 words). */
    for (unsigned draws = 1u; draws <= 300u; draws += 299u) {
        const uint32_t ran = g_st.run_compute, drawn = g_st.run_idvs, insns = g_st.total_insns;
        const uint32_t all = g_st.req_streams[REQ_RENDER | REQ_COMPUTE];
        CHECK(run_xfb(mc, &rpd.color[0], draws) == 0);
        CHECK(g_st.run_compute == ran + draws && g_st.run_idvs == drawn + draws &&
              (draws == 1u || g_st.total_insns > insns + 4096u));
        CHECK(g_st.req_streams[REQ_RENDER | REQ_COMPUTE] == all + 1u && g_st.bad_requests == 0u);
    }

    /* 5. Hardware HDMI scanout presentation (RGBA16F -> BGRA8 + letterbox clear) + bounds check. */
    CHECK(present(2003u, 0u, 64u, 32u, 512u, 115u, 0u, 0u, 16u, 8u, 96u, 48u, 0u) == 1);
    /* Every source holds encoded sRGB, the half-float one too: no blit may encode it again. */
    static const uint32_t shown[] = {70u, 71u, 80u, 81u, 115u};
    for (unsigned i = 0u; i < sizeof(shown) / sizeof(shown[0]); ++i) {
        g_blits = 0u;
        g_real_blit = mc->pipe->blit;
        mc->pipe->blit = note_blit;
        const int presented = present(2003u, 0u, 64u, 32u, 512u, shown[i], 0u, 0u, 16u, 8u, 96u, 48u, 0u);
        mc->pipe->blit = g_real_blit;
        CHECK(presented == 1 && g_blits == 1u);
        CHECK(!util_format_is_srgb(g_blit.src.format) && g_blit.dst.format == PIPE_FORMAT_B8G8R8A8_UNORM);
    }
    CHECK(present(2003u, 0u, 64u, 32u, 512u, 115u, 0u, 0u, 100u, 0u, 64u, 64u, 0u) == 0);
    CHECK(!present(2003u, 0u, 64u, 32u, 512u, 252u, 0u, 0u, 0u, 0u, 64u, 32u, 0u));
    CHECK(g_st.fb_imports == 1u);
    CHECK(present(2003u, 0u, 64u, 32u, 512u, 115u, 0u, 0u, 16u, 8u, 96u, 48u, 1u) == 1);
    CHECK(mali_ctx_get()->fb[0].res != mali_ctx_get()->fb[1].res && g_st.fb_imports == 2u);
    CHECK(!present(2003u, 0u, 64u, 32u, 512u, 115u, 0u, 0u, 16u, 8u, 96u, 48u, 2u));

    /* 5b. Regression check: incremental mali_sync_pre_submit across multiple draws balances
     * surface_writing BEGIN/END 1:1 and cleans each BO at most once. */
    {
        struct mali_ctx *ctx = mali_ctx_get();
        struct mali_sync_set ss;
        memset(&ss, 0, sizeof(ss));
        g_st.surf_write_begins = g_st.surf_write_ends = g_st.bo_syncs = 0u;
        mali_sync_add_write_sid(&ss, 55u);
        mali_sync_add_clean(&ss, MALUM_MALI_BO_HANDLE_BASE + 1u, 0u);
        CHECK(mali_sync_pre_submit(ctx, &ss));
        /* Second draw adds a new BO and repeats the same output sid. */
        mali_sync_add_write_sid(&ss, 55u);
        mali_sync_add_clean(&ss, MALUM_MALI_BO_HANDLE_BASE + 1u, 0u);
        mali_sync_add_clean(&ss, MALUM_MALI_BO_HANDLE_BASE + 2u, 0u);
        CHECK(mali_sync_pre_submit(ctx, &ss));
        CHECK(mali_sync_post_finish(ctx, &ss));
        CHECK(g_st.surf_write_begins == 1u && g_st.surf_write_ends == 1u && g_st.bo_syncs == 2u);
    }

    lose_stream = 1u;
    CHECK(present(2003u, 0u, 64u, 32u, 512u, 115u, 0u, 0u, 16u, 8u, 96u, 48u, 0u) == -1);
    /* The lost frame reports failure, its group is replaced, and the next frame works.
     * Mesa replaces it as well when it submits after the loss, so there may be two new groups. */
    const uint32_t replaced = groups_made;
    CHECK(replaced >= 2u && groups_gone == replaced - 1u);
    CHECK(present(2003u, 0u, 64u, 32u, 512u, 115u, 0u, 0u, 16u, 8u, 96u, 48u, 0u) == 1);
    pass = mfrp_pass_begin(&rpd, err, sizeof(err));
    CHECK(pass && mfrp_draw(pass, &ds, &dr, err, sizeof(err)) == 1);
    CHECK(mfrp_pass_end(pass, &gpu_us, err, sizeof(err)) == 1);
    CHECK(groups_made == replaced && g_st.null_tables == 0u);

    /* The kernel loses one stream of a pass, the first or the last. The passes after it use the same
     * target, buffers and VM timeline as the lost one: each must reach the kernel and succeed. */
    for (uint32_t lost = 1u; lost <= 2u; ++lost) {
        const uint32_t before = streams, made = groups_made;
        pass = mfrp_pass_begin(&rpd, err, sizeof(err));
        CHECK(pass && mfrp_draw(pass, &ds, &dr, err, sizeof(err)) == 1);
        CHECK(mfrp_pass_barrier(pass, err, sizeof(err)) == 1 &&
              mfrp_draw(pass, &ds, &dr, err, sizeof(err)) == 1);
        lose_stream = lost;
        CHECK(!mfrp_pass_end(pass, &gpu_us, err, sizeof(err)));
        CHECK(lose_stream == 0u && streams >= before + lost && groups_made > made);
        const uint32_t recovered = groups_made;
        for (unsigned i = 0u; i < 4u; ++i) {
            const uint32_t ran = streams;
            pass = mfrp_pass_begin(&rpd, err, sizeof(err));
            CHECK(pass && mfrp_draw(pass, &ds, &dr, err, sizeof(err)) == 1);
            CHECK(mfrp_pass_end(pass, &gpu_us, err, sizeof(err)) == 1);
            CHECK(streams > ran && groups_made == recovered);
        }
    }
    const uint32_t made = groups_made;

    struct mali_sync_set crowded = {0};
    for (unsigned sid = 1; sid <= MALI_MAX_TRACKED_SURFS + 1u; ++sid)
        mali_sync_add_wait_sid(&crowded, sid);
    CHECK(!mali_sync_pre_submit(mc, &crowded));

    /* Work the kernel never gave back keeps the context failed and the old group alive. */
    never_drains = true;
    lose_stream = 1u; /* of one: a second one would make Mesa replace the group */
    CHECK(present(2003u, 0u, 64u, 32u, 512u, 115u, 0u, 0u, 0u, 0u, 128u, 64u, 0u) == -1);
    never_drains = false;
    CHECK(present(2003u, 0u, 64u, 32u, 512u, 115u, 0u, 0u, 16u, 8u, 96u, 48u, 0u) == -1);
    CHECK(groups_made == made && groups_gone == made - 1u);

    /* Every other render stream, the blits of the present path included, went without compute. */
    CHECK(g_st.req_streams[REQ_RENDER | REQ_COMPUTE] == 2u && g_st.bad_requests == 0u);

    /* 6. Cache invalidation & reclaim. */
    mfcs_invalidate_bo(2001u);
    CHECK(mfrp_reclaim() == 1);

    mfrp_pipeline_destroy(rp_tex);
    mfrp_pipeline_destroy(rp_fb);
    mfrp_pipeline_destroy(rp_builtins);
    free(vs_air);
    free(fs_tex_air);
    free(fs_fb_air);
    free(fs_bi_air);
    free(vs_ids_air);
    free(cs_levels_air);
    free(cs_block_air);

    printf("ALL PASS: submits=%u insns=%u compute=%u idvs=%u frag=%u ft=%u ff=%u ext_wraps=%u fb=%u\n",
           g_st.submits, g_st.total_insns, g_st.run_compute, g_st.run_idvs, g_st.run_fragment,
           g_st.finish_tiling, g_st.finish_fragment, g_st.external_wraps, g_st.fb_imports);
    return 0;
}
