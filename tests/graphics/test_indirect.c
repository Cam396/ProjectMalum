/* Buffers and textures a function reaches through an argument buffer get numbers of their own, which the caller
 * binds for each draw; and get_num_samples() is the pipeline's sample count. */
#include "mfcs.c"
#include "mfv3d_offline.h"
#include "broadcom/compiler/v3d_compiler.h"

static struct mf_offline gpu;
static uint8_t bytes[65536];
static size_t size;
static char err[256];

static const char *vs = "indirect_vertex";
static struct mfrp_pipeline *pipeline(const char *fs, unsigned samples, unsigned attr_buffer) {
    struct mfrp_pipeline_desc d = {.vs_bitcode = bytes,
                                   .vs_size = size,
                                   .vs_name = vs,
                                   .fs_bitcode = bytes,
                                   .fs_size = size,
                                   .fs_name = fs,
                                   .color[0] = {.pixel_format = 81, .write_mask = 15},
                                   .rasterization_enabled = 1,
                                   .sample_count = samples,
                                   .has_vertex_desc = 1,
                                   .attr[0] = {.format = 31, .buffer = (uint8_t)attr_buffer}};
    d.layout[attr_buffer] = (struct mfrp_vertex_layout){.stride = 16, .step_function = 1, .step_rate = 1};
    return mfrp_pipeline_create(&d, err, sizeof(err));
}

static unsigned attr; /* the vertex buffer's number */
static struct rp_variant *draw(struct mfrp_pipeline *p, unsigned samples, uint8_t bound, struct mf_bo *rt,
                               struct mf_bo *vb) {
    struct mfrp_pass_desc pd = {.width = 64, .height = 64};
    pd.samples = samples;
    pd.color[0] = (struct mfrp_attachment){.pixel_format = 81,
                                           .handle = rt->handle,
                                           .va = rt->offset,
                                           .width = 64,
                                           .height = 64,
                                           .pitch = 256 * samples,
                                           .load = 2,
                                           .store = 1};
    struct mfrp_draw_state st = {.pipeline = p, .indirect_bound = bound};
    unsigned slot, buffer, id;
    st.vs.buffers[0] = (struct mfcs_buffer){.handle = vb->handle, .va = vb->offset, .size = 48};
    for (unsigned s = 0; s < 2; s++)
        for (unsigned i = 0; mfrp_pipeline_indirect(p, s, i, &slot, &buffer, &id); i++)
            (s ? &st.fs : &st.vs)->buffers[slot] =
                (struct mfcs_buffer){.handle = vb->handle, .va = vb->offset, .offset = 256 * id, .size = 32};
    st.vs.buffers[attr] = st.vs.buffers[0];
    const struct mfcs_texture picture = {
        .handle = vb->handle, .va = vb->offset, .width = 4, .height = 4, .pitch = 16, .pixel_format = 70};
    st.fs.textures[15] = picture;
    for (unsigned s = 0; s < 2; s++)
        for (unsigned i = 0; mfrp_pipeline_indirect_texture(p, s, i, &slot, &buffer, &id); i++) {
            struct mfcs_texture *t = &(s ? &st.fs : &st.vs)->textures[slot];
            *t = picture;
            if (!s) t->width = 16, t->height = 1, t->pitch = 64, t->pixel_format = 54;
        }
    st.viewport[2] = st.viewport[3] = 64;
    st.viewport[5] = 1;
    const struct mfrp_draw dr = {.primitive = 3, .vertex_count = 3, .instance_count = 1};
    struct mfrp_pass *ps = mfrp_pass_begin(&pd, err, sizeof(err));
    if (!ps) return NULL;
    char why[256] = "";
    const int ok = mfrp_draw(ps, &st, &dr, why, sizeof(why));
    if (!ok) {
        mfrp_pass_abort(ps);
        snprintf(err, sizeof(err), "%s", why);
        return NULL;
    }
    if (!mfrp_pass_end(ps, NULL, err, sizeof(err)) ||
        mf_validate_submit(&g_dev, &gpu.cl[gpu.cl_count - 1], gpu.bos, gpu.bo_count, NULL, stderr))
        return NULL;
    return p->variants;
}

/* get_num_samples() in the function as the pipeline keeps it: the constants it has instead of a query */
static bool samples_are(const struct mfrp_pipeline *p, int32_t want, int32_t other) {
    nir_shader *s = rp_clone_template(&p->fs);
    bool query = false, found = false, wrong = false;
    nir_foreach_function_impl(impl, s) {
        nir_foreach_block(block, impl) {
            nir_foreach_instr(i, block) {
                if (i->type == nir_instr_type_intrinsic &&
                    nir_instr_as_intrinsic(i)->intrinsic == nir_intrinsic_load_rasterization_samples_amd)
                    query = true;
                if (i->type != nir_instr_type_load_const) continue;
                const nir_load_const_instr *k = nir_instr_as_load_const(i);
                if (k->def.bit_size == 32 && k->value[0].i32 == want) found = true;
                if (k->def.bit_size == 32 && k->value[0].i32 == other) wrong = true;
            }
        }
    }
    ralloc_free(s);
    return found && !wrong && !query;
}

#define CHECK(c)                                                                                             \
    do {                                                                                                     \
        if (!(c)) {                                                                                          \
            fprintf(stderr, "line %d: %s (%s)\n", __LINE__, #c, err);                                        \
            return 1;                                                                                        \
        }                                                                                                    \
    } while (0)

int main(void) {
    FILE *file = fopen("indirect.bc", "rb");
    if (!file) return 1;
    size = fread(bytes, 1, sizeof(bytes), file);
    fclose(file);
    mf_offline_init(&gpu);
    CHECK(size && size < sizeof(bytes) && mfcs_init_backend(&mf_offline_ops, &gpu));
    struct mf_bo *rt = mf_bo_create(&g_dev, 256 * 1024, "colour"),
                 *vb = mf_bo_create(&g_dev, 4096, "vertices");
    CHECK(rt && vb);

    struct mfrp_pipeline *p = pipeline("indirect_fragment", 1, 0);
    CHECK(p);
    unsigned slot[3], buffer, id;
    CHECK(mfrp_pipeline_indirect(p, 0, 0, &slot[0], &buffer, &id) && buffer == 24 && id == 1);
    CHECK(!mfrp_pipeline_indirect(p, 0, 1, &slot[0], &buffer, &id));
    CHECK(mfrp_pipeline_indirect(p, 1, 0, &slot[1], &buffer, &id) && buffer == 24 && id == 3);
    CHECK(mfrp_pipeline_indirect(p, 1, 1, &slot[2], &buffer, &id) && buffer == 24 && id == 5);
    CHECK(!mfrp_pipeline_indirect(p, 1, 2, &slot[0], &buffer, &id) && slot[1] != slot[2]);
    CHECK(slot[1] != 24 && slot[1] != 17 && slot[2] != 24 && slot[2] != 17);
    CHECK(!mfrp_pipeline_indirect(NULL, 0, 0, &slot[0], &buffer, &id));
    puts("PASS argument buffer pointers are numbered by their [[id(n)]], once each");

    CHECK(!draw(p, 1, 0, rt, vb) && strstr(err, "not bound"));
    CHECK(draw(p, 1, 1, rt, vb));
    puts("PASS a draw whose argument buffers were not followed is refused");

    CHECK(!pipeline("indirect_dynamic", 1, 0) && strstr(err, "run time"));
    CHECK(!pipeline("indirect_value", 1, 0) && strstr(err, "only buffer pointers"));
    CHECK(!pipeline("sampler_fragment", 1, 0) && strstr(err, "a sampler"));
    puts("PASS what cannot be followed is refused when the pipeline is made");

    /* MoltenVK numbers its vertex buffers from 30 down, where these numbers come from too */
    const unsigned taken = slot[0];
    struct mfrp_pipeline *high = pipeline("indirect_fragment", 1, taken);
    CHECK(high && mfrp_pipeline_indirect(high, 0, 0, &slot[0], &buffer, &id) && slot[0] != taken &&
          buffer == 24);
    attr = taken;
    CHECK(draw(high, 1, 1, rt, vb));
    attr = 0;
    CHECK(mfrp_pipeline_indirect(p, 0, 0, &slot[0], &buffer, &id) && slot[0] == taken);
    puts("PASS a vertex buffer's number is not given to an argument buffer's buffer");

    vs = "texture_vertex";
    struct mfrp_pipeline *tex = pipeline("texture_fragment", 1, 0);
    CHECK(tex);
    CHECK(mfrp_pipeline_indirect(tex, 0, 0, &slot[0], &buffer, &id) && buffer == 3 && id == 0);
    CHECK(!mfrp_pipeline_indirect(tex, 0, 1, &slot[0], &buffer, &id) &&
          !mfrp_pipeline_indirect(tex, 1, 0, &slot[0], &buffer, &id));
    CHECK(mfrp_pipeline_indirect_texture(tex, 0, 0, &slot[0], &buffer, &id) && buffer == 3 && id == 2);
    CHECK(!mfrp_pipeline_indirect_texture(tex, 0, 1, &slot[0], &buffer, &id));
    CHECK(mfrp_pipeline_indirect_texture(tex, 1, 0, &slot[1], &buffer, &id) && buffer == 3 && id == 5);
    CHECK(mfrp_pipeline_indirect_texture(tex, 1, 1, &slot[2], &buffer, &id) && buffer == 3 && id == 6);
    CHECK(!mfrp_pipeline_indirect_texture(tex, 1, 2, &slot[0], &buffer, &id));
    CHECK(slot[1] != slot[2] && slot[1] < 15 && slot[2] < 15);
    CHECK(!mfrp_pipeline_indirect_texture(p, 1, 0, &slot[0], &buffer, &id) &&
          !mfrp_pipeline_indirect_texture(NULL, 0, 0, &slot[0], &buffer, &id));
    CHECK(!draw(tex, 1, 0, rt, vb) && strstr(err, "not bound"));
    CHECK(draw(tex, 1, 1, rt, vb));
    puts("PASS textures in an argument buffer get numbers the function does not use itself");
    vs = "indirect_vertex";

    struct mfrp_pipeline *one = pipeline("samples_fragment", 1, 0),
                         *four = pipeline("samples_fragment", 4, 0);
    CHECK(one && four);
    CHECK(samples_are(one, 1, 4) && samples_are(four, 4, 1));
    CHECK(draw(one, 1, 0, rt, vb) == NULL && draw(one, 1, 1, rt, vb) && draw(four, 4, 1, rt, vb));
    puts("PASS get_num_samples() is the pipeline's sample count");
    mfrp_pipeline_destroy(p);
    mfrp_pipeline_destroy(high);
    mfrp_pipeline_destroy(tex);
    mfrp_pipeline_destroy(one);
    mfrp_pipeline_destroy(four);
    return 0;
}
