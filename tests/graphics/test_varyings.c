/* Every kind of value a vertex function can hand to its fragment function, compiled for V3D as a render
 * pipeline. test_air_values.c checks the values themselves. */
#include "mfcs.c"
#include "mfv3d_offline.h"
#include "broadcom/compiler/v3d_compiler.h"

static struct mf_offline gpu;

int main(void) {
    static const struct {
        const char *name;
        unsigned lanes;
        bool flat;
    } cases[] = {{"bool1", 1, true},  {"bool3", 3, true},  {"char1", 1, true},   {"uchar1", 1, true},
                 {"uchar4", 4, true}, {"short2", 2, true}, {"ushort1", 1, true}, {"int1", 1, true},
                 {"uint3", 3, true},  {"half2", 2, false}, {"float4", 4, false}};
    static uint8_t bytes[65536];
    char err[256] = "";
    FILE *file = fopen("varyings.bc", "rb");
    if (!file) return 1;
    const size_t n = fread(bytes, 1, sizeof(bytes), file);
    fclose(file);
    mf_offline_init(&gpu);
    if (!n || n == sizeof(bytes) || !mfcs_init_backend(&mf_offline_ops, &gpu)) return 1;
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        char vs[32], fs[32];
        snprintf(vs, sizeof(vs), "%s_vertex", cases[i].name);
        snprintf(fs, sizeof(fs), "%s_fragment", cases[i].name);
        for (unsigned samples = 1; samples <= 4; samples += 3) {
            struct mfrp_pipeline_desc d = {.vs_bitcode = bytes,
                                           .vs_size = n,
                                           .vs_name = vs,
                                           .fs_bitcode = bytes,
                                           .fs_size = n,
                                           .fs_name = fs,
                                           .color[0] = {.pixel_format = 124, .write_mask = 15},
                                           .rasterization_enabled = 1,
                                           .sample_count = samples};
            struct mfrp_pipeline *p = mfrp_pipeline_create(&d, err, sizeof(err));
            struct rp_key key = {0};
            struct rp_variant *v = p ? rp_get_variant(p, &key, err, sizeof(err)) : NULL;
            const struct v3d_fs_prog_data *prog = v ? (const void *)v->rp.fs.prog_data : NULL;
            if (!prog || prog->num_inputs != cases[i].lanes ||
                prog->flat_shade_flags[0] != (cases[i].flat ? (1u << cases[i].lanes) - 1 : 0)) {
                fprintf(stderr, "varying %s, %u samples failed (%u inputs, flat %x): %s\n", cases[i].name,
                        samples, prog ? prog->num_inputs : 0, prog ? prog->flat_shade_flags[0] : 0, err);
                return 1;
            }
            mfrp_pipeline_destroy(p);
        }
    }
    puts("PASS bool, 8, 16 and 32-bit values from the vertex to the fragment function");
    return 0;
}
