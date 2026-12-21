/* A fragment function that is told by a configuration buffer what to draw: each draw's configuration
 * is compiled in, and the program is the one its code would give without the choice. */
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
    struct rp_variant *v = p->variants;
    while (v && (v->key.config_size != config_size || memcmp(v->key.config, config, config_size)))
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

int main(void) {
    FILE *file = fopen("config.bc", "rb");
    if (!file) return 1;
    size = fread(bytes, 1, sizeof(bytes), file);
    fclose(file);
    mf_offline_init(&gpu);
    CHECK(size && size < sizeof(bytes) && mfcs_init_backend(&mf_offline_ops, &gpu));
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

    /* without a configuration the CPU can see (or a short one) the shader reads the buffer */
    struct rp_variant *full = draw(p, NULL, 0, rt, vb);
    CHECK(full && full->rp.fs.qpu_count > vl->rp.fs.qpu_count && p->nvariants == 5);
    CHECK(!draw(p, single, 8, rt, vb) && p->nvariants == 5);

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

    /* the same pipeline out of the AIR disk cache */
    char dir[] = "/tmp/malum-config-XXXXXX";
    CHECK(mkdtemp(dir) && mfcs_set_shader_cache_dir(dir));
    for (unsigned round = 0; round < 2; round++) {
        struct mfrp_pipeline *q = pipeline("config_fragment");
        CHECK(q && mfrp_pipeline_config(q, &n) == 0 && n == 16);
        struct rp_variant *w = draw(q, single, 16, rt, vb);
        CHECK(w && w->rp.fs.qpu_count == vs->rp.fs.qpu_count);
        mfrp_pipeline_destroy(q);
    }
    puts("PASS other buffers are left alone, and the AIR disk cache keeps the configuration argument");

    mfrp_pipeline_destroy(p);
    mfrp_pipeline_destroy(other);
    mfrp_pipeline_destroy(direct);
    return 0;
}
