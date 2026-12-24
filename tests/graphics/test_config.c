/* A fragment function that is told by a configuration buffer what to draw: each draw's configuration
 * is compiled in, and the program is the one its code would give without the choice. */
#define RP_LARGE_VALUES 0
#define RP_MAX_CONFIGS 6
#include "mfcs.c"
#include "mfv3d_offline.h"
#include "broadcom/compiler/v3d_compiler.h"

static struct mf_offline gpu;
static uint8_t bytes[65536];
static size_t size;
static char err[256];

static struct mfrp_pipeline *pipeline(const char *fs) {
    const struct mfrp_pipeline_desc d = {.vs_bitcode = bytes,
                                         .vs_size = size,
                                         .vs_name = "config_vertex",
                                         .fs_bitcode = bytes,
                                         .fs_size = size,
                                         .fs_name = fs,
                                         .color[0] = {.pixel_format = 81, .write_mask = 15},
                                         .rasterization_enabled = 1,
                                         .sample_count = 1,
                                         .has_vertex_desc = 1,
                                         .layout[0] = {.stride = 16, .step_function = 1, .step_rate = 1},
                                         .attr[0] = {.format = 31}};
    struct mfrp_pipeline *p = mfrp_pipeline_create(&d, err, sizeof(err));
    if (!p) fprintf(stderr, "%s: %s\n", fs, err);
    return p;
}

/* Draws with the configuration; the variant the draw used, NULL if it failed. */
static struct rp_variant *draw(struct mfrp_pipeline *p, const void *config, uint32_t config_size,
                               struct mf_bo *rt, struct mf_bo *vb) {
    struct mfrp_pass_desc pd = {.width = 64, .height = 64};
    pd.color[0] = (struct mfrp_attachment){.pixel_format = 81,
                                           .handle = rt->handle,
                                           .va = rt->offset,
                                           .width = 64,
                                           .height = 64,
                                           .pitch = 256,
                                           .load = 2,
                                           .store = 1};
    struct mfrp_draw_state st = {.pipeline = p, .config = config, .config_size = config_size};
    st.vs.buffers[0] = (struct mfcs_buffer){.handle = vb->handle, .va = vb->offset, .size = 48};
    for (unsigned i = 0; i < 2; i++)
        st.fs.buffers[i] = (struct mfcs_buffer){.handle = vb->handle, .va = vb->offset, .size = 4096};
    st.viewport[2] = st.viewport[3] = 64;
    st.viewport[5] = 1;
    const struct mfrp_draw dr = {.primitive = 3, .vertex_count = 3, .instance_count = 1};
    struct mfrp_pass *ps = mfrp_pass_begin(&pd, err, sizeof(err));
    if (!ps || !mfrp_draw(ps, &st, &dr, err, sizeof(err)) || !mfrp_pass_end(ps, NULL, err, sizeof(err)) ||
        mf_validate_submit(&g_dev, &gpu.cl[gpu.cl_count - 1], gpu.bos, gpu.bo_count, NULL, stderr)) {
        fprintf(stderr, "%s: draw failed: %s\n", p->name, err);
        return NULL;
    }
    struct rp_key key = {0};
    rp_config_key(p, &st, &key);
    if (key.config_size != config_size) return NULL;
    struct rp_variant *v = p->variants;
    while (v && (v->key.config_size != config_size || memcmp(v->key.config, key.config, sizeof(key.config))))
        v = v->next;
    return v;
}

#define CHECK(c)                                                                                             \
    do {                                                                                                     \
        if (!(c)) {                                                                                          \
            fprintf(stderr, "line %d: %s (%s)\n", __LINE__, #c, err);                                        \
            return 1;                                                                                        \
        }                                                                                                    \
    } while (0)

/* A fragment function gets a version for the zeros and ones in its buffer, and draws the same with it. */
struct values {
    float on;
    uint8_t gap[12];
    uint16_t half;
    uint8_t gap2[2], byte, gap3[11];
    float v[4];
};
_Static_assert(sizeof(struct values) == 48, "layout of the function's buffer");

static bool wait_done(struct mfrp_pipeline *p) {
    for (unsigned i = 0; i < 5000; i++) {
        bool busy = false;
        pthread_mutex_lock(&p->lock);
        for (const struct rp_variant *v = p->variants; v; v = v->next)
            busy |= v->state != RP_V_DONE;
        pthread_mutex_unlock(&p->lock);
        if (!busy) return true;
        usleep(1000);
    }
    return false;
}

static int check_values(void) {
    const struct mfrp_pipeline_desc d = {.vs_bitcode = bytes,
                                         .vs_size = size,
                                         .vs_name = "config_vertex",
                                         .fs_bitcode = bytes,
                                         .fs_size = size,
                                         .fs_name = "values_fragment",
                                         .color[0] = {.pixel_format = 115, .write_mask = 15},
                                         .rasterization_enabled = 1,
                                         .sample_count = 1,
                                         .has_vertex_desc = 1,
                                         .layout[0] = {.stride = 16, .step_function = 1, .step_rate = 1},
                                         .attr[0] = {.format = 31},
                                         .defer_translation = 1};
    struct mfrp_pipeline *p = mfrp_pipeline_create(&d, err, sizeof(err));
    struct rp_key general;
    CHECK(p && rp_ensure_translated(p, err, sizeof(err)) && rp_predict_key(p, &general));
    CHECK(p->nfields == 7);
    struct values off = {.on = 0, .half = 0x3c00, .byte = 1, .v = {5, 5, 5, 5}};
    struct values on = {.on = 1, .half = 0x4000, .byte = 0, .v = {5, 5, 0, 5}};
    struct mfrp_draw_state st = {.pipeline = p, .fs_values = 1};
    struct mfcs_buffer *b = &st.fs.buffers[2];

    /* what is left of the function */
    const struct {
        const struct values *u;
        bool inline_bytes;
        uint32_t size;
        unsigned loads;
        float red;
    } cases[] = {
        {&off, true, sizeof(off), 0, 0.5f},
        {&off, false, sizeof(off), 0, 0.5f},
        {&on, false, sizeof(on), 1, -1}, /* the half is 2 */
        {&off, false, 17, 2, -1},        /* the buffer ends within the half */
    };
    for (unsigned i = 0; i < ARRAY_SIZE(cases); i++) {
        *b = (struct mfcs_buffer){.size = cases[i].size, .contents = cases[i].u};
        if (cases[i].inline_bytes) *b = (struct mfcs_buffer){.bytes = cases[i].u, .bytes_len = cases[i].size};
        struct rp_key key = general;
        CHECK(rp_values_key(p, &st, &key));
        nir_shader *s = rp_clone_template(&p->fs);
        NIR_PASS(_, s, nir_lower_returns);
        rp_fold(s, NULL, &(struct rp_values){p, key.fs_values});
        nir_validate_shader(s, "values");
        unsigned loads = 0;
        float red = -1;
        nir_foreach_function_impl(impl, s) {
            nir_foreach_block(block, impl) {
                nir_foreach_instr(instr, block) {
                    if (instr->type != nir_instr_type_intrinsic) continue;
                    nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
                    loads += in->intrinsic == nir_intrinsic_load_ubo;
                    if (in->intrinsic != nir_intrinsic_store_deref) continue;
                    const nir_scalar x = nir_scalar_resolved(in->src[1].ssa, 0);
                    red = nir_scalar_is_const(x) ? nir_scalar_as_float(x) : -1;
                }
            }
        }
        ralloc_free(s);
        if (loads != cases[i].loads || red != cases[i].red)
            fprintf(stderr, "case %u: %u loads, red %g\n", i, loads, red);
        CHECK(loads == cases[i].loads && red == cases[i].red);
    }

    /* two kinds of draws in turn: each gets its version after some draws, and no draw waits for one */
    unsigned made = 0;
    for (unsigned i = 0; i < 40; i++) {
        *b = (struct mfcs_buffer){.size = sizeof(on), .contents = i & 1 ? &on : &off};
        const struct rp_variant *v = rp_values_variant(p, &st, &general);
        CHECK(i >= 14 || !v);
        CHECK(i < 16 || v);
        made += v != NULL;
        CHECK(i < 13 || wait_done(p));
    }
    CHECK(p->nvalue_variants == 2 && made >= 24);
    st.fs_values = 0;
    CHECK(!rp_values_variant(p, &st, &general));
    /* values that change all the time */
    st.fs_values = 1;
    for (unsigned i = 0; i < 400; i++) {
        off.half = (uint16_t)(0x3c01 + i % 50);
        off.v[0] = i % 3 == 0;
        off.v[1] = i % 5 == 0;
        off.v[2] = i % 7 == 0;
        off.v[3] = i % 11 == 0;
        off.on = i % 13 == 0;
        off.byte = i % 2;
        *b = (struct mfcs_buffer){.size = sizeof(off), .contents = &off};
        rp_values_variant(p, &st, &general);
    }
    CHECK(p->nvalue_variants <= 16 && wait_done(p));
    mfrp_pipeline_destroy(p);
    puts(
        "PASS a large shader gets a version for the zeros and ones in its buffers, and no draw waits for it");
    return 0;
}

/* What a configuration leaves can be a constant NaN, a texture that is not there for one. Clamped it is 0,
 * as when the shader finds out only as it runs. */
static int check_nan(void) {
    for (unsigned bits = 16; bits <= 32; bits += 16) {
        for (unsigned i = 0; i < 5; i++) {
            nir_builder b =
                nir_builder_init_simple_shader(MESA_SHADER_COMPUTE, mf_nir_options(&g_dev), "nan");
            nir_def *zero = nir_imm_floatN_t(&b, 0, bits), *one = nir_imm_floatN_t(&b, 1, bits);
            nir_def *x = nir_u2fN(&b, nir_load_local_invocation_index(&b), bits);
            nir_def *v = i < 4 ? nir_fadd(&b, x, nir_fmul(&b, x, nir_imm_floatN_t(&b, NAN, bits)))
                               : nir_fmul(&b, x, x);
            v = i == 1   ? nir_fsat(&b, v)
                : i == 2 ? nir_fmin(&b, nir_fmax(&b, v, zero), one)
                : i == 3 ? nir_fmax(&b, nir_fneg(&b, v), zero)
                         : nir_fmax(&b, v, zero);
            nir_store_ssbo(&b, v, nir_imm_int(&b, 0), nir_imm_int(&b, 0), .align_mul = 4);
            bool progress = true;
            while (progress) {
                progress = false;
                NIR_PASS(progress, b.shader, nir_opt_algebraic);
                NIR_PASS(progress, b.shader, nir_opt_constant_folding);
                NIR_PASS(progress, b.shader, nir_opt_copy_prop);
                NIR_PASS(progress, b.shader, nir_opt_dce);
            }
            unsigned clamps = 0;
            float stored = -1;
            nir_foreach_block(block, nir_shader_get_entrypoint(b.shader)) {
                nir_foreach_instr(instr, block) {
                    if (instr->type == nir_instr_type_alu)
                        clamps += nir_instr_as_alu(instr)->op == nir_op_fmax;
                    if (instr->type != nir_instr_type_intrinsic) continue;
                    nir_intrinsic_instr *in = nir_instr_as_intrinsic(instr);
                    if (in->intrinsic != nir_intrinsic_store_ssbo) continue;
                    const nir_scalar s = nir_scalar_resolved(in->src[0].ssa, 0);
                    if (nir_scalar_is_const(s)) stored = nir_scalar_as_float(s);
                }
            }
            ralloc_free(b.shader);
            if (i < 4 ? stored != 0 : clamps)
                fprintf(stderr, "nan %u, %u bits: %g, %u clamps\n", i, bits, stored, clamps);
            /* the last one may be NaN for all the compiler knows: that clamp still goes */
            CHECK(i < 4 ? stored == 0 : clamps == 0);
        }
    }
    puts("PASS a constant NaN is 0 after a clamp");
    return 0;
}

/* WindowServer's pipelines are translated on a compile thread. One with a configuration waits for its draw
 * to know it: the whole shader is never compiled, neither ahead of the draw nor by it. */
static unsigned notes, waits;
static void note(const char *line) {
    if (strstr(line, "config_fragment") && strstr(line, "configuration 01000000")) notes++;
    if (strstr(line, "while a draw waited")) waits++;
}

static int check_deferred(struct mf_bo *rt, struct mf_bo *vb, unsigned folded) {
    const struct mfrp_pipeline_desc d = {.vs_bitcode = bytes,
                                         .vs_size = size,
                                         .vs_name = "config_vertex",
                                         .fs_bitcode = bytes,
                                         .fs_size = size,
                                         .fs_name = "config_fragment",
                                         .color[0] = {.pixel_format = 81, .write_mask = 15},
                                         .rasterization_enabled = 1,
                                         .sample_count = 1,
                                         .has_vertex_desc = 1,
                                         .layout[0] = {.stride = 16, .step_function = 1, .step_rate = 1},
                                         .attr[0] = {.format = 31},
                                         .defer_translation = 1};
    mfrp_set_compile_note(note);
    struct mfrp_pipeline *p = mfrp_pipeline_create(&d, err, sizeof(err));
    CHECK(p);
    static uint8_t single[4096] = {1}, constant[4096] = {0, 9, 9, 9, 255, 0, 51, 255};
    struct mfrp_draw_state st = {.pipeline = p, .fs_values = 1};
    for (unsigned i = 0; i < 2; i++)
        st.fs.buffers[i] = (struct mfcs_buffer){.handle = vb->handle, .va = vb->offset, .size = 4096};
    st.fs.buffers[0].contents = single;
    /* asked for ahead of the draw: translated, then this configuration's version, on the compile thread */
    int ready = 0;
    for (unsigned i = 0; i < 5000 && !ready; i++) {
        ready = mfrp_draw_ready(&st, err, sizeof(err));
        if (!ready) usleep(1000);
    }
    CHECK(ready == 1 && wait_done(p) && p->nvariants == 1);
    CHECK(notes == 1 && !waits);
    CHECK(p->variants->key.config_size == 16 && p->variants->rp.fs.qpu_count == folded);

    /* the draw takes that one, and another configuration gets its own */
    struct mfrp_pass_desc pd = {.width = 64, .height = 64};
    pd.color[0] = (struct mfrp_attachment){.pixel_format = 81,
                                           .handle = rt->handle,
                                           .va = rt->offset,
                                           .width = 64,
                                           .height = 64,
                                           .pitch = 256,
                                           .load = 2,
                                           .store = 1};
    st.vs.buffers[0] = (struct mfcs_buffer){.handle = vb->handle, .va = vb->offset, .size = 48};
    st.viewport[2] = st.viewport[3] = 64;
    st.viewport[5] = 1;
    const struct mfrp_draw dr = {.primitive = 3, .vertex_count = 3, .instance_count = 1};
    const struct {
        const void *contents;
        uint32_t size;
        uint8_t values;
        uint32_t variants;
    } draws[] = {
        {single, 4096, 1, 1}, {constant, 4096, 1, 2},
        {single, 8, 1, 3},    /* the buffer ends within the configuration: the shader reads it */
        {NULL, 4096, 1, 3},   /* the CPU cannot see it: the same */
        {single, 4096, 0, 3}, /* not wanted: the same */
    };
    for (unsigned i = 0; i < ARRAY_SIZE(draws); i++) {
        st.fs.buffers[0].contents = draws[i].contents;
        st.fs.buffers[0].size = draws[i].size;
        st.fs_values = draws[i].values;
        struct mfrp_pass *ps = mfrp_pass_begin(&pd, err, sizeof(err));
        CHECK(ps && mfrp_draw(ps, &st, &dr, err, sizeof(err)) && mfrp_pass_end(ps, NULL, err, sizeof(err)));
        CHECK(p->nvariants == draws[i].variants);
    }
    CHECK(wait_done(p) && notes == 1 && waits == 2);
    mfrp_set_compile_note(NULL);
    mfrp_pipeline_destroy(p);
    puts("PASS a deferred pipeline is compiled for its draws' configurations, never as a whole");
    return 0;
}

int main(void) {
    FILE *file = fopen("config.bc", "rb");
    if (!file) return 1;
    size = fread(bytes, 1, sizeof(bytes), file);
    fclose(file);
    mf_offline_init(&gpu);
    CHECK(size && size < sizeof(bytes) && mfcs_init_backend(&mf_offline_ops, &gpu));
    if (check_nan()) return 1;
    struct mf_bo *rt = mf_bo_create(&g_dev, 64 * 1024, "colour"),
                 *vb = mf_bo_create(&g_dev, 4096, "vertices");
    CHECK(rt && vb);

    struct mfrp_pipeline *p = pipeline("config_fragment"), *other = pipeline("other_fragment"),
                         *direct = pipeline("direct_fragment");
    CHECK(p && other && direct);
    uint32_t n = 0;
    CHECK(mfrp_pipeline_config(p, &n) == 0 && n == 16);
    CHECK(mfrp_pipeline_config(other, NULL) < 0 && mfrp_pipeline_config(direct, NULL) < 0);
    CHECK(mfrp_pipeline_config(NULL, NULL) < 0);

    /* one program per configuration, and the same one again for the same bytes elsewhere */
    uint8_t constant[16] = {0, 9, 9, 9, 255, 0, 51, 255}, blue[16] = {0, 9, 9, 9, 0, 0, 255, 255},
            single[16] = {1}, sum[16] = {[0] = 2, [9] = 3}, again[16];
    memcpy(again, constant, sizeof(again));
    struct rp_variant *vc = draw(p, constant, 16, rt, vb), *vb2 = draw(p, blue, 16, rt, vb),
                      *vs = draw(p, single, 16, rt, vb), *vl = draw(p, sum, 16, rt, vb);
    CHECK(vc && vb2 && vs && vl);
    CHECK(vc != vb2 && vc != vs && vs != vl && p->nvariants == 4);
    CHECK(draw(p, again, 16, rt, vb) == vc && p->nvariants == 4);
    /* bytes that the function never reads make no version of their own */
    again[1] = 77;
    again[15] = 1;
    CHECK(draw(p, again, 16, rt, vb) == vc && p->nvariants == 4);

    /* without a configuration the CPU can see (or a short one) the shader reads the buffer */
    struct rp_variant *full = draw(p, NULL, 0, rt, vb);
    CHECK(full && full->rp.fs.qpu_count > vl->rp.fs.qpu_count && p->nvariants == 5);
    CHECK(!draw(p, single, 8, rt, vb) && p->nvariants == 5);

    /* the versions of a pipeline are limited: later configurations are drawn by the whole shader */
    CHECK(p->nconfigs == 4);
    for (uint8_t i = 0; i < 40; i++) {
        const uint8_t many[16] = {0, 0, 0, 0, i, 1, 2, 3};
        struct rp_variant *w = draw(p, many, 16, rt, vb);
        CHECK((i < 2) == (w != NULL) && p->nconfigs <= 6 && p->nvariants <= 7);
    }
    CHECK(draw(p, single, 16, rt, vb) == vs && p->nvariants == 7);

    /* what the choice leaves: exactly the function that makes no choice */
    struct rp_variant *vd = draw(direct, NULL, 0, rt, vb);
    CHECK(vd && vd->rp.fs.qpu_count == vs->rp.fs.qpu_count);
    const struct v3d_prog_data *a = vs->rp.fs.prog_data, *b = vd->rp.fs.prog_data;
    CHECK(a->uniforms.count == b->uniforms.count &&
          !memcmp(a->uniforms.contents, b->uniforms.contents,
                  a->uniforms.count * sizeof(a->uniforms.contents[0])));
    CHECK(vc->rp.fs.qpu_count <= vs->rp.fs.qpu_count);
    puts("PASS a draw's configuration is compiled in: one variant per configuration, no code left of the "
         "choices");

    /* another type's buffer is never compiled in, whatever the draw offers */
    CHECK(draw(other, NULL, 0, rt, vb) && !draw(other, single, 16, rt, vb) && other->nvariants == 1);

    CHECK(!check_values());
    CHECK(!check_deferred(rt, vb, vs->rp.fs.qpu_count));

    /* the same pipeline out of the AIR disk cache */
    char dir[] = "/tmp/malum-config-XXXXXX";
    CHECK(mkdtemp(dir) && mfcs_set_shader_cache_dir(dir));
    for (unsigned round = 0; round < 2; round++) {
        struct mfrp_pipeline *q = pipeline("config_fragment");
        CHECK(q && mfrp_pipeline_config(q, &n) == 0 && n == 16);
        struct rp_variant *w = draw(q, single, 16, rt, vb);
        CHECK(w && w->rp.fs.qpu_count == vs->rp.fs.qpu_count);
        mfrp_pipeline_destroy(q);
        mf_shader_cache_flush(&g_dev);
    }
    puts("PASS other buffers are left alone, and the AIR disk cache keeps the configuration argument");

    mfrp_pipeline_destroy(p);
    mfrp_pipeline_destroy(other);
    mfrp_pipeline_destroy(direct);
    return 0;
}
