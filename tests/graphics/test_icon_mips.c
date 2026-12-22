/* test_icon_mips.c - images drawn smaller than they are (the Dock's icons).
 *
 * Draws a 128x128 image whose levels hold different noise through mfws_draw, runs the shader of the draw that
 * comes out on the host, and compares pixels with icon_mips_expected.h: what CoreAnimation draws on an M1
 * from the same levels. Reading level 0 only, as before, must not pass. */
#include "mfws.h"

#include "mfv3d.h"
#include "mfv3d_offline.h"
static bool take_draw(struct mf_job *job, const struct mf_draw *draw);
#define mf_job_draw take_draw
#include "mfws.c"
#undef mf_job_draw
#include "util/half_float.h"

#define SIZE 128
struct expected {
    int filter, levels, w, h;
    uint32_t pixel[64]; /* 0xrrggbb at x = (2i + 1) w / 16, y = (2j + 1) h / 16 */
};
static const struct expected cases[] = {
#include "icon_mips_expected.h"
};

static struct mf_draw got;
static struct mf_bo *image_bo; /* mfws imports it by handle, without a CPU mapping */
static int draws, failed;
static bool take_draw(struct mf_job *job, const struct mf_draw *draw) {
    got = *draw;
    draws++;
    return mf_job_draw(job, draw);
}
#define CHECK(c, ...)                                                                                        \
    do {                                                                                                     \
        if (!(c)) {                                                                                          \
            failed = 1;                                                                                      \
            printf("FAIL icon_mips: " __VA_ARGS__);                                                          \
        }                                                                                                    \
    } while (0)

static float vary[2][4];
/* a varying or a constant load at a known offset -> its value */
static bool known(nir_builder *b, nir_intrinsic_instr *in, void *data) {
    (void)data;
    nir_def *c[4];
    const unsigned n = in->def.num_components;
    b->cursor = nir_before_instr(&in->instr);
    if (in->intrinsic == nir_intrinsic_load_deref) {
        const nir_variable *v = nir_intrinsic_get_var(in, 0);
        if (!v || v->data.mode != nir_var_shader_in) return false;
        for (unsigned i = 0; i < n; i++)
            c[i] = nir_imm_float(b, vary[v->data.location - VARYING_SLOT_VAR0][i]);
    } else if (in->intrinsic == nir_intrinsic_load_ubo) {
        if (!nir_src_is_const(in->src[0]) || !nir_src_is_const(in->src[1])) return false;
        const unsigned u = nir_src_as_uint(in->src[0]), o = got.ubo_offset[u] + nir_src_as_uint(in->src[1]);
        if (o + 4 * n > got.ubo_bo[u]->size) {
            CHECK(0, "read at %u outside buffer %u\n", o, u);
            exit(1);
        }
        const struct mf_bo *from = got.ubo_bo[u]->map ? got.ubo_bo[u] : image_bo;
        CHECK(from->handle == got.ubo_bo[u]->handle, "buffer %u is not the image\n", u);
        for (unsigned i = 0; i < n; i++) {
            uint32_t w;
            memcpy(&w, (const uint8_t *)from->map + o + 4 * i, 4);
            c[i] = nir_imm_int(b, (int)w);
        }
    } else {
        return false;
    }
    nir_def_replace(&in->def, nir_vec(b, c, n));
    return true;
}

static void run(uint64_t key, float u, float v, float out[4]) {
    vary[0][0] = u;
    vary[0][1] = v;
    vary[1][0] = vary[1][1] = vary[1][2] = vary[1][3] = 1.0f;
    nir_shader *s = build_fs(key);
    NIR_PASS(_, s, nir_lower_vars_to_ssa);
    bool more = true;
    while (more) {
        more = false;
        NIR_PASS(more, s, nir_shader_intrinsics_pass, known, nir_metadata_control_flow, NULL);
        NIR_PASS(more, s, nir_opt_copy_prop);
        NIR_PASS(more, s, nir_opt_constant_folding);
        NIR_PASS(more, s, nir_opt_dce);
    }
    int stores = 0;
    nir_foreach_function_impl(impl, s) nir_foreach_block(block, impl) nir_foreach_instr(i, block) {
        if (i->type != nir_instr_type_intrinsic) continue;
        nir_intrinsic_instr *st = nir_instr_as_intrinsic(i);
        if (st->intrinsic != nir_intrinsic_store_deref) continue;
        for (int k = 0; k < 4; k++) {
            const nir_scalar c = nir_scalar_resolved(st->src[1].ssa, k);
            if (nir_scalar_is_const(c)) {
                out[k] = nir_scalar_as_float(c);
                stores++;
            }
        }
    }
    CHECK(stores == 4, "the shader did not reduce to a colour\n");
    ralloc_free(s);
}

static uint32_t noise(int level, int x, int y) {
    uint32_t v = (uint32_t)x * 73856093u ^ (uint32_t)y * 19349663u ^ (uint32_t)(level + 1) * 83492791u;
    v ^= v >> 13;
    v *= 0x5bd1e995u;
    return (v ^ v >> 15) & 0xffffffu;
}

/* the image, all levels in one buffer with padded rows, as the plug-in lays a texture out */
static struct mfws_surface image(struct mf_bo *bo, int levels, bool f16) {
    struct mfws_surface s = {.handle = bo->handle,
                             .va = bo->offset,
                             .width = SIZE,
                             .height = SIZE,
                             .bpp = f16 ? 8 : 4,
                             .fmt = f16 ? MFWS_FMT_RGBA16F : MFWS_FMT_BGRA8,
                             .normalized = 1,
                             .linear = 1,
                             .levels = (uint8_t)levels,
                             .bo_offset = 256};
    uint32_t at = 0;
    for (int l = 0; l < levels; l++) {
        const int n = SIZE >> l;
        const uint32_t pitch = ((uint32_t)n * s.bpp + 63u) & ~63u;
        if (l) {
            s.level[l].offset = at;
            s.level[l].pitch = pitch;
        } else {
            s.pitch = pitch;
        }
        for (int y = 0; y < n; y++)
            for (int x = 0; x < n; x++) {
                const uint32_t v = noise(l, x, y);
                uint8_t *p =
                    (uint8_t *)bo->map + s.bo_offset + at + (uint32_t)y * pitch + (uint32_t)x * s.bpp;
                const uint32_t px = 0xff000000u | v;
                const uint16_t h[4] = {_mesa_float_to_half((float)(v >> 16) / 255.0f),
                                       _mesa_float_to_half((float)(v >> 8 & 255) / 255.0f),
                                       _mesa_float_to_half((float)(v & 255) / 255.0f),
                                       _mesa_float_to_half(1.0f)};
                memcpy(p, f16 ? (const void *)h : (const void *)&px, s.bpp);
            }
        at += pitch * (uint32_t)n;
    }
    s.len = s.bo_offset + at;
    return s;
}

/* the largest and the mean difference from the expected picture, in 1/255 */
static void compare(const struct expected *e, struct mf_bo *target, struct mf_bo *bo, bool f16, bool levels,
                    float *worst, float *mean, unsigned *instructions) {
    struct mfws_draw d = {.op = MFWS_OP_IMG, .count = 4, .strip = 1};
    d.dst = (struct mfws_surface){.handle = target->handle,
                                  .va = target->offset,
                                  .width = 256,
                                  .height = 256,
                                  .pitch = 1024,
                                  .len = 256 * 1024,
                                  .bpp = 4,
                                  .fmt = MFWS_FMT_BGRA8};
    d.tex[0] = image(bo, e->levels, f16);
    d.tex[0].mip = levels ? (uint8_t)e->filter : MFWS_MIP_NONE;
    d.clip_x1 = d.clip_y1 = 256;
    const float x0 = 16, y0 = 16, x1 = 16 + (float)e->w, y1 = 16 + (float)e->h;
    const struct mfws_vertex v[4] = {{x0, y0, 0, 0, 0, 0, 1, 1, 1, 1},
                                     {x1, y0, 1, 0, 0, 0, 1, 1, 1, 1},
                                     {x0, y1, 0, 1, 0, 0, 1, 1, 1, 1},
                                     {x1, y1, 1, 1, 0, 0, 1, 1, 1, 1}};
    d.verts = v;
    draws = 0;
    CHECK(mfws_draw(0, &d) == 1 && draws == 1, "%dx%d was not drawn\n", e->w, e->h);
    uint64_t key = 0;
    for (int i = 0; i < MAX_PIPES; i++)
        if (g_pipes[i].ok && &g_pipes[i].p == got.pipeline) key = g_pipes[i].key;
    *instructions = got.pipeline->fs.qpu_count;
    *worst = *mean = 0;
    for (int k = 0; k < 64; k++) {
        const int x = (2 * (k % 8) + 1) * e->w / 16, y = (2 * (k / 8) + 1) * e->h / 16;
        float c[4] = {0};
        run(key, ((float)x + 0.5f) / (float)e->w, ((float)y + 0.5f) / (float)e->h, c);
        for (int i = 0; i < 3; i++) {
            const float diff = fabsf(c[i] * 255.0f - (float)(e->pixel[k] >> (16 - 8 * i) & 255));
            *worst = fmaxf(*worst, diff);
            *mean += diff / 192.0f;
        }
    }
    mfws_flush();
}

int main(void) {
    struct mf_offline backend;
    mf_offline_init(&backend);
    if (!mfws_init_backend(&mf_offline_ops, &backend, NULL, NULL)) return 1;
    struct mf_bo *target = mf_bo_create(&g_dev, 256 * 1024, "target");
    struct mf_bo *bo = mf_bo_create(&g_dev, 256 << 10, "image");
    if (!target || !bo) return 1;
    image_bo = bo;
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const struct expected *e = &cases[i];
        float worst[3], mean[3];
        unsigned n[3];
        compare(e, target, bo, false, false, &worst[0], &mean[0], &n[0]);
        compare(e, target, bo, false, true, &worst[1], &mean[1], &n[1]);
        compare(e, target, bo, true, true, &worst[2], &mean[2], &n[2]);
        printf("  %-6s %3dx%-3d  level 0: %5.1f mean, %5.1f worst   BGRA8: %.2f, %.2f (%u instructions, was "
               "%u)   "
               "RGBA16F: %.2f, %.2f (%u)\n",
               e->filter == MFWS_MIP_FOUR ? "four" : "linear", e->w, e->h, mean[0], worst[0], mean[1],
               worst[1], n[1], n[0], mean[2], worst[2], n[2]);
        CHECK(mean[0] > 5.0f, "level 0 alone passes at %dx%d, the test shows nothing\n", e->w, e->h);
        CHECK(worst[1] < 1.5f && worst[2] < 1.5f, "wrong picture at %dx%d\n", e->w, e->h);
    }

    /* an exact half stays on level 1 when the corners are rounded; a larger or equal size reads level 0 */
    struct mip_pick p = mip_pick(MFWS_MIP_FOUR, 5, 1.99999f, 2.0f);
    CHECK(p.level == 1 && p.gu == 0 && p.gv == 0, "half size: level %u\n", p.level);
    p = mip_pick(MFWS_MIP_FOUR, 5, 1.0f, 1.0f);
    CHECK(p.level == 0 && p.gu == 0, "full size: level %u\n", p.level);
    p = mip_pick(MFWS_MIP_LINEAR, 5, 0.5f, 0.25f);
    CHECK(p.level == 0 && p.frac == 0, "enlarged: level %u\n", p.level);
    p = mip_pick(MFWS_MIP_LINEAR, 5, 1000.0f, 3.0f);
    CHECK(p.level == 4 && p.frac == 0, "past the last level: level %u\n", p.level);
    p = mip_pick(MFWS_MIP_NEAREST, 5, 3.0f, 3.0f);
    CHECK(p.level == 2 && p.frac == 0, "nearest: level %u\n", p.level);
    if (!failed) puts("PASS icon_mips");
    return failed;
}
