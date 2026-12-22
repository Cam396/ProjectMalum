/* What WebGL 2 draws to and how, without a GPU: the tile buffer's configuration, clear words and image
 * format of the integer and small-float targets, blending of 32-bit floats in the shader, lines and
 * points under culling, wireframe triangles, and vertex functions that only write buffers. */
#include "mfcs.c"
#include "mfv3d_offline.h"
#include "broadcom/cle/v3d_decoder.h"
#include "broadcom/common/v3d_tiling.h"
#include "pipe/p_state.h"
#include "broadcom/compiler/v3d_compiler.h"
#include "broadcom/qpu/qpu_instr.h"

#define __gen_user_data void
#define __gen_address_type uint32_t
#define __gen_address_offset(reloc) (*(reloc))
#define __gen_emit_reloc(cl, reloc)
#define __gen_unpack_address(cl, s, e) (__gen_unpack_uint(cl, s, e) << (31 - (e - s)))
#include "broadcom/common/v3d_macros.h"
#include "broadcom/cle/v3dx_pack.h"

static struct mf_offline gpu;
static struct v3d_spec *spec;
static uint8_t bytes[65536];
static size_t size;
static char err[256];
static struct mf_bo *rt, *vb;

#define CHECK(c)                                                                                             \
    do {                                                                                                     \
        if (!(c)) {                                                                                          \
            fprintf(stderr, "line %d: %s (%s)\n", __LINE__, #c, err);                                        \
            exit(1);                                                                                         \
        }                                                                                                    \
    } while (0)

static const uint8_t *memory(uint32_t at) {
    for (uint32_t i = 0; i < gpu.bo_count; i++)
        if (at >= gpu.bos[i]->offset && at < gpu.bos[i]->offset + gpu.bos[i]->size)
            return (const uint8_t *)gpu.bos[i]->map + (at - gpu.bos[i]->offset);
    return NULL;
}

/* the first packet with this opcode from 'at' on */
static const uint8_t *find(uint32_t at, uint32_t end, uint8_t opcode) {
    while (at < end) {
        const uint8_t *p = memory(at);
        CHECK(p);
        if (*p == opcode) return p;
        struct v3d_group *g = v3d_spec_find_instruction(spec, p);
        CHECK(g);
        at += v3d_group_get_length(g);
    }
    return NULL;
}

/* how many instructions of a shader read the tile buffer, or start a write to memory */
static void count(const struct mf_shader *s, unsigned *tile_reads, unsigned *stores) {
    const uint64_t *code = (const uint64_t *)((const uint8_t *)s->bo->map + s->code_offset);
    *tile_reads = *stores = 0;
    for (uint32_t i = 0; i < s->qpu_count; i++) {
        struct v3d_qpu_instr in;
        CHECK(v3d_qpu_instr_unpack(g_dev.devinfo, code[i], &in));
        if (in.type != V3D_QPU_INSTR_TYPE_ALU) continue;
        *tile_reads += in.sig.ldtlb || in.sig.ldtlbu;
        *stores += in.alu.add.op != V3D_QPU_A_NOP && in.alu.add.magic_write &&
                   in.alu.add.waddr == V3D_QPU_WADDR_TMUD;
        *stores += in.alu.mul.op != V3D_QPU_M_NOP && in.alu.mul.magic_write &&
                   in.alu.mul.waddr == V3D_QPU_WADDR_TMUD;
    }
}

static struct mfrp_pipeline_desc describe(const char *fs, uint32_t format) {
    struct mfrp_pipeline_desc d = {.vs_bitcode = bytes,
                                   .vs_size = size,
                                   .vs_name = "plain_vertex",
                                   .fs_bitcode = bytes,
                                   .fs_size = size,
                                   .fs_name = fs,
                                   .color[0] = {.pixel_format = format, .write_mask = 15},
                                   .rasterization_enabled = 1,
                                   .sample_count = 1,
                                   .has_vertex_desc = 1,
                                   .attr[0] = {.format = 31}};
    d.layout[0] = (struct mfrp_vertex_layout){.stride = 16, .step_function = 1, .step_rate = 1};
    return d;
}

/* one draw to a 64 x 64 target; the job it became */
static const struct mf_submit_cl *run(struct mfrp_pipeline *p, uint32_t format, uint32_t cpp,
                                      const double clear[4], unsigned primitive, unsigned cull, bool lines) {
    struct mfrp_pass_desc pd = {.width = 64, .height = 64};
    pd.color[0] = (struct mfrp_attachment){.pixel_format = format,
                                           .handle = rt->handle,
                                           .va = rt->offset,
                                           .width = 64,
                                           .height = 64,
                                           .pitch = 64 * cpp,
                                           .load = 2,
                                           .store = 1};
    memcpy(pd.color[0].clear, clear, sizeof(pd.color[0].clear));
    struct mfrp_draw_state st = {.pipeline = p, .cull_mode = (uint8_t)cull, .fill_lines = lines};
    st.vs.buffers[0] = (struct mfcs_buffer){.handle = vb->handle, .va = vb->offset, .size = 48};
    st.vs.buffers[1] = (struct mfcs_buffer){.handle = vb->handle, .va = vb->offset + 1024, .size = 48};
    st.viewport[2] = st.viewport[3] = 64;
    st.viewport[5] = 1;
    const struct mfrp_draw dr = {.primitive = (uint8_t)primitive, .vertex_count = 3, .instance_count = 1};
    struct mfrp_pass *ps = mfrp_pass_begin(&pd, err, sizeof(err));
    CHECK(ps);
    CHECK(mfrp_draw(ps, &st, &dr, err, sizeof(err)));
    CHECK(mfrp_pass_end(ps, NULL, err, sizeof(err)));
    const struct mf_submit_cl *s = &gpu.cl[gpu.cl_count - 1];
    CHECK(!mf_validate_submit(&g_dev, s, gpu.bos, gpu.bo_count, NULL, stderr));
    return s;
}

static const double kNone[4] = {0, 0, 0, 0}, kUnit[4] = {1, 0.5, -1, 7};

static void targets(void) {
    enum { I8 = 0, I16 = 1, I32 = 2, U8 = 4, U16 = 5, U32 = 6, F16 = 9 };
    static const double sign[4] = {-2, 1000, -40000, 3e9}, plus[4] = {7, 1000, 70000, 4294967295.0};
    static const struct {
        uint32_t metal, cpp;
        unsigned type, words, image;
        const double *clear;
        uint32_t low; /* the first 32 bits of the clear colour in the tile buffer */
    } t[] = {
        {14, 1, I8, 1, V3D_OUTPUT_IMAGE_FORMAT_R8I, sign, 0x7f807ffe},
        {34, 2, I8, 1, V3D_OUTPUT_IMAGE_FORMAT_RG8I, sign, 0x7f807ffe},
        {74, 4, I8, 1, V3D_OUTPUT_IMAGE_FORMAT_RGBA8I, sign, 0x7f807ffe},
        {33, 2, U8, 1, V3D_OUTPUT_IMAGE_FORMAT_RG8UI, plus, 0xffffff07},
        {73, 4, U8, 1, V3D_OUTPUT_IMAGE_FORMAT_RGBA8UI, plus, 0xffffff07},
        {24, 2, I16, 1, V3D_OUTPUT_IMAGE_FORMAT_R16I, sign, 0x03e8fffe},
        {64, 4, I16, 1, V3D_OUTPUT_IMAGE_FORMAT_RG16I, sign, 0x03e8fffe},
        {114, 8, I16, 2, V3D_OUTPUT_IMAGE_FORMAT_RGBA16I, sign, 0x03e8fffe},
        {23, 2, U16, 1, V3D_OUTPUT_IMAGE_FORMAT_R16UI, plus, 0x03e80007},
        {113, 8, U16, 2, V3D_OUTPUT_IMAGE_FORMAT_RGBA16UI, plus, 0x03e80007},
        {91, 4, U16, 2, V3D_OUTPUT_IMAGE_FORMAT_RGB10_A2UI, plus, 0x03e80007},
        {54, 4, I32, 1, V3D_OUTPUT_IMAGE_FORMAT_R32I, sign, 0xfffffffe},
        {104, 8, I32, 2, V3D_OUTPUT_IMAGE_FORMAT_RG32I, sign, 0xfffffffe},
        {124, 16, I32, 4, V3D_OUTPUT_IMAGE_FORMAT_RGBA32I, sign, 0xfffffffe},
        {103, 8, U32, 2, V3D_OUTPUT_IMAGE_FORMAT_RG32UI, plus, 7},
        {123, 16, U32, 4, V3D_OUTPUT_IMAGE_FORMAT_RGBA32UI, plus, 7},
        {20, 2, U16, 1, V3D_OUTPUT_IMAGE_FORMAT_R16UI, kUnit, 0x8000ffff},
        {60, 4, U16, 1, V3D_OUTPUT_IMAGE_FORMAT_RG16UI, kUnit, 0x8000ffff},
        {110, 8, U16, 2, V3D_OUTPUT_IMAGE_FORMAT_RGBA16UI, kUnit, 0x8000ffff},
        {22, 2, I16, 1, V3D_OUTPUT_IMAGE_FORMAT_R16I, kUnit, 0x40007fff},
        {62, 4, I16, 1, V3D_OUTPUT_IMAGE_FORMAT_RG16I, kUnit, 0x40007fff},
        {112, 8, I16, 2, V3D_OUTPUT_IMAGE_FORMAT_RGBA16I, kUnit, 0x40007fff},
        {12, 1, I8, 1, V3D_OUTPUT_IMAGE_FORMAT_R8I, kUnit, 0x7f81407f},
        {32, 2, I8, 1, V3D_OUTPUT_IMAGE_FORMAT_RG8I, kUnit, 0x7f81407f},
        {72, 4, I8, 1, V3D_OUTPUT_IMAGE_FORMAT_RGBA8I, kUnit, 0x7f81407f},
        {92, 4, F16, 2, V3D_OUTPUT_IMAGE_FORMAT_R11F_G11F_B10F, kUnit, 0x38003c00},
    };
    for (size_t i = 0; i < ARRAY_SIZE(t); i++) {
        const bool f = t[i].type == F16 || t[i].clear == kUnit;
        struct mfrp_pipeline_desc d = describe(f               ? "float_fragment"
                                               : t[i].type < 4 ? "int_fragment"
                                                               : "uint_fragment",
                                               t[i].metal);
        d.color[0].blend = !f; /* integers are not blended, whatever the pipeline says */
        struct mfrp_pipeline *p = mfrp_pipeline_create(&d, err, sizeof(err));
        CHECK(p);
        const struct mf_submit_cl *s = run(p, t[i].metal, t[i].cpp, t[i].clear, 3, 0, false);
        struct V3D71_TILE_RENDERING_MODE_CFG_RENDER_TARGET_PART1 one = {0};
        /* every packet of the tile rendering mode has the same opcode; the kind is in its low bits */
        const uint8_t *q;
        for (uint32_t at = s->rcl_start;; at += V3D71_TILE_RENDERING_MODE_CFG_RENDER_TARGET_PART1_length) {
            q = find(at, s->rcl_end, V3D71_TILE_RENDERING_MODE_CFG_RENDER_TARGET_PART1_opcode);
            CHECK(q);
            if ((q[1] & 7) == 2) break;
        }
        V3D71_TILE_RENDERING_MODE_CFG_RENDER_TARGET_PART1_unpack(q, &one);
        snprintf(err, sizeof(err), "format %u: type %u, %u, clear %08x", t[i].metal,
                 one.internal_type_and_clamping, one.internal_bpp, one.clear_color_low_bits);
        CHECK((unsigned)one.internal_type_and_clamping == t[i].type);
        CHECK(1u << one.internal_bpp == t[i].words);
        CHECK(one.clear_color_low_bits == t[i].low);
        struct V3D71_STORE_TILE_BUFFER_GENERAL st = {0};
        q = find(s->rcl_start, s->rcl_end, V3D71_START_ADDRESS_OF_GENERIC_TILE_LIST_opcode);
        CHECK(q);
        uint32_t from, to;
        memcpy(&from, q + 1, 4);
        memcpy(&to, q + 5, 4);
        q = find(from, to, V3D71_STORE_TILE_BUFFER_GENERAL_opcode);
        CHECK(q);
        V3D71_STORE_TILE_BUFFER_GENERAL_unpack(q, &st);
        CHECK((unsigned)st.output_image_format == t[i].image && !st.r_b_swap && !st.channel_reverse);
        CHECK(st.height_in_ub_or_stride == 64 * t[i].cpp);
        mfrp_pipeline_destroy(p);
    }
    printf("PASS %zu integer and small-float targets: type, size, clear colour and stored format\n",
           ARRAY_SIZE(t));
}

static void float_blend(void) {
    static const uint32_t format[3] = {55, 105, 125}, cpp[3] = {4, 8, 16};
    for (unsigned i = 0; i < 3; i++)
        for (unsigned blend = 0; blend < 2; blend++) {
            struct mfrp_pipeline_desc d = describe("float_fragment", format[i]);
            d.color[0].blend = (uint8_t)blend;
            d.color[0].src_rgb = d.color[0].src_a = 13; /* blend alpha */
            d.color[0].dst_rgb = d.color[0].dst_a = 1;
            struct mfrp_pipeline *p = mfrp_pipeline_create(&d, err, sizeof(err));
            CHECK(p);
            const struct mf_submit_cl *s = run(p, format[i], cpp[i], kNone, 3, 0, false);
            const uint8_t *q = find(s->bcl_start, s->bcl_end, V3D71_CFG_BITS_opcode);
            struct V3D71_CFG_BITS cfg;
            CHECK(q);
            V3D71_CFG_BITS_unpack(q, &cfg);
            CHECK(!cfg.blend_enable); /* the hardware would blend halves */
            struct rp_key key = {0};
            struct rp_variant *v = rp_get_variant(p, &key, err, sizeof(err));
            CHECK(v);
            unsigned reads, stores, constant = 0;
            count(&v->rp.fs, &reads, &stores);
            CHECK(blend ? reads > 0 : reads == 0);
            for (uint32_t u = 0; u < v->rp.fs.prog_data->uniforms.count; u++)
                constant += v->rp.fs.prog_data->uniforms.contents[u] == QUNIFORM_BLEND_CONSTANT_A;
            CHECK(blend ? constant > 0 : constant == 0);
            mfrp_pipeline_destroy(p);
        }
    puts("PASS 32-bit float targets are blended by the shader, with the blend colour");
}

/* four samples of 128 bits each: the tiles get small enough for the tile buffer */
static void float_samples(void) {
    struct mfrp_pipeline_desc d = describe("float_fragment", 125);
    d.sample_count = 4;
    struct mfrp_pipeline *p = mfrp_pipeline_create(&d, err, sizeof(err));
    CHECK(p);
    struct mfrp_pass_desc pd = {.width = 64, .height = 64, .samples = 4};
    pd.color[0] = (struct mfrp_attachment){.pixel_format = 125,
                                           .handle = rt->handle,
                                           .va = rt->offset,
                                           .width = 64,
                                           .height = 64,
                                           .pitch = 128 * 16,
                                           .load = 2,
                                           .store = 1};
    struct mfrp_draw_state st = {.pipeline = p};
    st.vs.buffers[0] = (struct mfcs_buffer){.handle = vb->handle, .va = vb->offset, .size = 48};
    st.viewport[2] = st.viewport[3] = 64;
    st.viewport[5] = 1;
    const struct mfrp_draw dr = {.primitive = 3, .vertex_count = 3, .instance_count = 1};
    struct mfrp_pass *ps = mfrp_pass_begin(&pd, err, sizeof(err));
    CHECK(ps && ps->job.tile_w * ps->job.tile_h * 4 * 16 <= 64 * 64 * 4 * 4);
    CHECK(mfrp_draw(ps, &st, &dr, err, sizeof(err)) && mfrp_pass_end(ps, NULL, err, sizeof(err)));
    CHECK(!mf_validate_submit(&g_dev, &gpu.cl[gpu.cl_count - 1], gpu.bos, gpu.bo_count, NULL, stderr));
    pd.color[0].resolve_handle = rt->handle; /* the tile buffer cannot average them */
    pd.color[0].resolve_va = rt->offset;
    pd.color[0].resolve_pitch = 64 * 16;
    pd.color[0].resolve = 1;
    CHECK(!mfrp_pass_begin(&pd, err, sizeof(err)) && strstr(err, "cannot be resolved"));
    err[0] = 0;
    mfrp_pipeline_destroy(p);
    puts("PASS 4x 32-bit float targets are drawn and stored, not resolved by the tile buffer");
}

static void faces(void) {
    struct mfrp_pipeline_desc d = describe("float_fragment", 81);
    struct mfrp_pipeline *p = mfrp_pipeline_create(&d, err, sizeof(err));
    CHECK(p);
    for (unsigned primitive = 0; primitive < 5; primitive++)
        for (unsigned cull = 0; cull < 3; cull++)
            for (unsigned lines = 0; lines < 2; lines++) {
                const struct mf_submit_cl *s = run(p, 81, 4, kNone, primitive, cull, lines);
                struct V3D71_CFG_BITS cfg;
                const uint8_t *q = find(s->bcl_start, s->bcl_end, V3D71_CFG_BITS_opcode);
                CHECK(q);
                V3D71_CFG_BITS_unpack(q, &cfg);
                CHECK(cfg.enable_forward_facing_primitive == (primitive < 3 || cull != 1));
                CHECK(primitive < 3 || cfg.enable_reverse_facing_primitive == (cull != 2));
                CHECK(cfg.direct3d_wireframe_triangles_mode == lines);
            }
    mfrp_pipeline_destroy(p);
    puts("PASS culling keeps points and lines, triangles drawn as lines");
}

static void stores_only(void) {
    struct mfrp_pipeline_desc d = describe(NULL, 81);
    d.vs_name = "storing_vertex";
    d.fs_bitcode = NULL;
    d.fs_size = 0;
    d.rasterization_enabled = 0;
    struct mfrp_pipeline *p = mfrp_pipeline_create(&d, err, sizeof(err));
    CHECK(p);
    for (unsigned primitive = 0; primitive < 5; primitive++) {
        const struct mf_submit_cl *s = run(p, 81, 4, kNone, primitive, 0, false);
        struct V3D71_CFG_BITS cfg;
        const uint8_t *q = find(s->bcl_start, s->bcl_end, V3D71_CFG_BITS_opcode);
        CHECK(q);
        V3D71_CFG_BITS_unpack(q, &cfg);
        CHECK(!cfg.enable_forward_facing_primitive && !cfg.enable_reverse_facing_primitive);
    }
    struct rp_key key = {0};
    struct rp_variant *v = rp_get_variant(p, &key, err, sizeof(err));
    CHECK(v);
    unsigned reads, stores;
    count(&v->rp.cs, &reads, &stores);
    CHECK(stores >= 4);
    CHECK(mfrp_pipeline_writes_memory(p));
    mfrp_pipeline_destroy(p);
    puts("PASS vertex functions without rasterization store from the coordinate shader, no face is drawn");
}

/* the shader's address of a stencil byte against Mesa's tiling of the same image */
static void stencil_layout(void) {
    static const uint32_t shapes[][3] = {{65, 47, 1},   {1, 1, 1},     {130, 94, 4},
                                         {835, 540, 1}, {835, 512, 1}, {900, 700, 4}};
    unsigned xored = 0, checked = 0;
    for (unsigned i = 0; i < ARRAY_SIZE(shapes); i++) {
        const uint32_t f = shapes[i][2] == 4 ? 2 : 1, w = shapes[i][0] * f, h = shapes[i][1] * f;
        const struct mfcs_texture t = {.pixel_format = 261,
                                       .width = shapes[i][0],
                                       .height = shapes[i][1],
                                       .kind = f == 2 ? MFCS_TEX_2D_MS : MFCS_TEX_2D};
        const uint32_t row = tex_row(&t, 0), bytes_ = mf_surface_uif_size_fmt(w, h, MF_FORMAT_S8);
        uint8_t *image = malloc(bytes_), *plain = malloc((size_t)w * h);
        CHECK(image && plain);
        uint32_t seed = 1;
        for (uint32_t k = 0; k < bytes_; k++)
            image[k] = (uint8_t)((seed = seed * 1103515245 + 12345) >> 16);
        const struct pipe_box box = {.width = (int)w, .height = (int)h, .depth = 1};
        v3d_load_tiled_image(plain, w, image, 0, row >> 31 ? V3D_TILING_UIF_XOR : V3D_TILING_UIF_NO_XOR, 1,
                             (row & 0x7fffffff) * 16, &box);
        xored += row >> 31;
        for (unsigned k = 0; k < 400; k++) {
            const uint32_t x = k < 4 ? (k & 1) * (w - 1) : (seed = seed * 1103515245 + 12345) / 65536 % w;
            const uint32_t y = k < 4 ? (k >> 1) * (h - 1) : (seed = seed * 1103515245 + 12345) / 65536 % h;
            nir_builder b =
                nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, mf_nir_options(&g_dev), "address");
            nir_def *a = stencil_address(&b, nir_imm_int(&b, (int)x), nir_imm_int(&b, (int)y),
                                         nir_imm_int(&b, (int)row));
            nir_store_ssbo(&b, a, nir_imm_int(&b, 0), nir_imm_int(&b, 0), .align_mul = 4, .write_mask = 1);
            while (nir_opt_constant_folding(b.shader))
                ;
            nir_foreach_block(block, b.impl)
                nir_foreach_instr(in, block) if (in->type == nir_instr_type_intrinsic) {
                const uint32_t at = (uint32_t)nir_src_as_uint(nir_instr_as_intrinsic(in)->src[0]);
                CHECK(at < bytes_ && image[at] == plain[y * w + x]);
                checked++;
            }
            ralloc_free(b.shader);
        }
        free(image), free(plain);
    }
    CHECK(xored && xored < ARRAY_SIZE(shapes) && checked == 400 * ARRAY_SIZE(shapes));
    puts("PASS a shader finds each stencil byte where V3D's tiling puts it");
}

/* a [[stencil]] output: one draw for the depth, then one for every bit of the write mask */
static void stencil_output(void) {
    struct mfrp_pipeline_desc d = describe("stencil_fragment", 81);
    d.depth_format = d.stencil_format = 260;
    struct mfrp_pipeline *p = mfrp_pipeline_create(&d, err, sizeof(err));
    CHECK(p && p->fs.info.writes_stencil);
    struct mf_bo *zs = mf_bo_create(&g_dev, 1024 * 1024, "depth and stencil");
    CHECK(zs);
    for (unsigned mask = 0; mask < 256; mask += 51) {
        struct mfrp_pass_desc pd = {.width = 64, .height = 64};
        pd.color[0] = (struct mfrp_attachment){.pixel_format = 81,
                                               .handle = rt->handle,
                                               .va = rt->offset,
                                               .width = 64,
                                               .height = 64,
                                               .pitch = 256,
                                               .load = 2,
                                               .store = 1};
        pd.depth = pd.stencil = (struct mfrp_attachment){.pixel_format = 260,
                                                         .handle = zs->handle,
                                                         .va = zs->offset,
                                                         .width = 64,
                                                         .height = 64,
                                                         .pitch = mfrp_zs_pitch(64, 64),
                                                         .load = 1,
                                                         .store = 1};
        struct mfrp_draw_state st = {
            .pipeline = p, .depth_compare = 7, .depth_write = 1, .stencil_enabled = 1};
        st.stencil_front = st.stencil_back = (struct mfrp_stencil_face){
            .compare = 7, .pass = 2, .read_mask = 255, .write_mask = (uint8_t)mask};
        st.vs.buffers[0] = (struct mfcs_buffer){.handle = vb->handle, .va = vb->offset, .size = 48};
        st.viewport[2] = st.viewport[3] = 64;
        st.viewport[5] = 1;
        struct mfrp_draw dr = {.primitive = 3, .vertex_count = 3, .instance_count = 1};
        struct mfrp_pass *ps = mfrp_pass_begin(&pd, err, sizeof(err));
        CHECK(ps && mfrp_draw(ps, &st, &dr, err, sizeof(err)));
        dr.instance_count = 2; /* they could overlap */
        CHECK(!mfrp_draw(ps, &st, &dr, err, sizeof(err)));
        dr.instance_count = 1;
        st.stencil_back.compare = 3;
        CHECK(!mfrp_draw(ps, &st, &dr, err, sizeof(err)));
        CHECK(mfrp_pass_end(ps, NULL, err, sizeof(err)));
        const struct mf_submit_cl *s = &gpu.cl[gpu.cl_count - 1];
        CHECK(!mf_validate_submit(&g_dev, s, gpu.bos, gpu.bo_count, NULL, stderr));
        unsigned draws = 0, written = 0;
        struct V3D71_CFG_BITS cfg = {0};
        struct V3D71_STENCIL_CFG sc = {0};
        struct V3D71_COLOR_WRITE_MASKS cw = {0};
        for (uint32_t at = s->bcl_start; at < s->bcl_end;) {
            const uint8_t *q = memory(at);
            CHECK(q);
            if (*q == V3D71_CFG_BITS_opcode) V3D71_CFG_BITS_unpack(q, &cfg);
            if (*q == V3D71_STENCIL_CFG_opcode) V3D71_STENCIL_CFG_unpack(q, &sc);
            if (*q == V3D71_COLOR_WRITE_MASKS_opcode) V3D71_COLOR_WRITE_MASKS_unpack(q, &cw);
            if (*q == V3D71_VERTEX_ARRAY_PRIMS_opcode) {
                CHECK(cfg.stencil_enable && cfg.z_updates_enable == !draws);
                if (!draws)
                    CHECK(sc.stencil_ref_value == 0 && sc.stencil_write_mask == mask);
                else {
                    CHECK(sc.stencil_ref_value == 255 && util_bitcount(sc.stencil_write_mask) == 1);
                    CHECK((cw.mask & 15) == 15); /* a set bit keeps the channel */
                    CHECK(!(written & sc.stencil_write_mask));
                    written |= sc.stencil_write_mask;
                }
                draws++;
            }
            at += v3d_group_get_length(v3d_spec_find_instruction(spec, q));
        }
        CHECK(written == mask && draws == 1 + util_bitcount(mask));
    }
    struct rp_key key = {.stencil_bit = 1};
    struct rp_variant *v = rp_get_variant(p, &key, err, sizeof(err));
    CHECK(v);
    const struct v3d_fs_prog_data *fs = (const void *)v->rp.fs.prog_data;
    CHECK(fs->disable_ez && (!fs->writes_z || fs->writes_z_from_fep));
    mfrp_pipeline_destroy(p);
    mf_bo_destroy(&g_dev, zs);
    puts("PASS a stencil output is drawn once for the depth and once for every bit");
}

int main(void) {
    FILE *file = fopen("targets.bc", "rb");
    if (!file) return 1;
    size = fread(bytes, 1, sizeof(bytes), file);
    fclose(file);
    mf_offline_init(&gpu);
    CHECK(size && size < sizeof(bytes) && mfcs_init_backend(&mf_offline_ops, &gpu));
    spec = v3d_spec_load(g_dev.devinfo);
    rt = mf_bo_create(&g_dev, 256 * 1024, "colour");
    vb = mf_bo_create(&g_dev, 4096, "vertices");
    CHECK(spec && rt && vb);
    targets();
    float_blend();
    float_samples();
    faces();
    stores_only();
    stencil_layout();
    stencil_output();
    return 0;
}
