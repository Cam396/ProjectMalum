/* test_air_values.c - the values air2nir's NIR gives, for intrinsics whose edge cases a translation
 * that merely compiles can get wrong.
 *
 * Usage: test_air_values AIRDIR
 *   AIRDIR holds values.bc, assembled from tests/graphics/air-unit/values.ll.
 *
 * Each kernel is translated and optimised with the V3D options while its input is still unknown, as
 * in the driver. The input loads are then replaced by constants and NIR's constant folding evaluates
 * what is left. tests/air.sh runs this on macOS, tests/test_air_values.py on Linux. */
#include "air2nir.h"
#include "compiler/nir/nir.h"
#include "compiler/nir/nir_builder.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef __APPLE__
/* Linux does not build the V3D winsys that provides this, and its pinned Mesa has no room for
 * all of v3d/nir_options.h: these are the fields that touch the operations below. */
static const nir_shader_compiler_options options = {
    .lower_bit_count = true,
    .lower_find_lsb = true,
    .lower_ufind_msb = true,
    .has_uclz = true,
    .lower_to_scalar = true,
    .lower_int64_options = (nir_lower_int64_options)~0u,
};
const struct nir_shader_compiler_options *mf_nir_options(struct mf_device *dev) {
    (void)dev;
    return &options;
}
#endif

static int failures;

static void optimise(nir_shader *s) {
    bool progress;
    do {
        progress = false;
        NIR_PASS(progress, s, nir_lower_vars_to_ssa);
        NIR_PASS(progress, s, nir_lower_alu_to_scalar, NULL, NULL);
        NIR_PASS(progress, s, nir_opt_copy_prop);
        NIR_PASS(progress, s, nir_opt_algebraic);
        NIR_PASS(progress, s, nir_opt_constant_folding);
        NIR_PASS(progress, s, nir_opt_cse);
        NIR_PASS(progress, s, nir_opt_dce);
    } while (progress);
}

/* Replace every load from buffer 0 by the bytes of 'in'. */
static void set_input(nir_shader *s, const uint8_t *in, size_t size) {
    nir_foreach_function_impl(impl, s) nir_foreach_block(block, impl) nir_foreach_instr_safe(instr, block) {
        if (instr->type != nir_instr_type_intrinsic) continue;
        nir_intrinsic_instr *load = nir_instr_as_intrinsic(instr);
        if (load->intrinsic != nir_intrinsic_load_ubo || !nir_src_is_const(load->src[1])) continue;
        const uint64_t off = nir_src_as_uint(load->src[1]);
        const unsigned bytes = load->def.bit_size / 8;
        if (off + (uint64_t)bytes * load->def.num_components > size) continue;
        nir_const_value v[NIR_MAX_VEC_COMPONENTS] = {0};
        for (unsigned i = 0; i < load->def.num_components; i++)
            memcpy(&v[i], in + off + i * bytes, bytes);
        nir_builder b = nir_builder_at(nir_before_instr(instr));
        nir_def_replace(&load->def, nir_build_imm(&b, load->def.num_components, load->def.bit_size, v));
    }
}

/* Copy what the shader stores into 'out'. Returns the number of bytes stored; 0 if one of the
 * stores is not a constant. */
static size_t get_output(nir_shader *s, uint8_t *out, size_t size) {
    size_t stored = 0;
    nir_foreach_function_impl(impl, s) nir_foreach_block(block, impl) nir_foreach_instr(instr, block) {
        if (instr->type != nir_instr_type_intrinsic) continue;
        nir_intrinsic_instr *st = nir_instr_as_intrinsic(instr);
        if (st->intrinsic != nir_intrinsic_store_ssbo) continue;
        if (!nir_src_is_const(st->src[0]) || !nir_src_is_const(st->src[2])) return 0;
        const unsigned bytes = nir_src_bit_size(st->src[0]) / 8;
        const uint64_t off = nir_src_as_uint(st->src[2]);
        u_foreach_bit(i, nir_intrinsic_write_mask(st)) {
            const uint64_t v = nir_src_comp_as_uint(st->src[0], i);
            if (off + (i + 1) * bytes > size) return 0;
            memcpy(out + off + i * bytes, &v, bytes);
            stored += bytes;
        }
    }
    return stored;
}

static bool evaluate(const void *bc, size_t bc_size, const char *name, const uint8_t *in, size_t in_size,
                     uint8_t *out, size_t out_size) {
    struct mf_air_varyings v = {0};
    struct mf_air_info info;
    char err[256];
    nir_shader *s = mf_air_to_nir(NULL, bc, bc_size, name, NULL, &v, &info, err, sizeof(err));
    if (!s) {
        fprintf(stderr, "FAIL %s: %s\n", name, err);
        return false;
    }
    optimise(s);
    set_input(s, in, in_size);
    optimise(s);
    const bool ok = get_output(s, out, out_size) == out_size;
    if (!ok) {
        fprintf(stderr, "FAIL %s: the results do not fold to constants\n", name);
        nir_print_shader(s, stderr);
    }
    ralloc_free(s);
    return ok;
}

static void check_bits(const void *bc, size_t bc_size, const char *name, unsigned bits, unsigned ncomp) {
    static const char *const ops[] = {"ctz", "clz", "popcount"};
    const uint64_t mask = ~0ull >> (64 - bits);
    const uint64_t values[] = {0,
                               1,
                               1ull << (bits - 1),
                               mask,
                               6,
                               0x5a5a5a5a5a5a5a5aull & mask,
                               (1ull << (bits / 2)) & mask,
                               0x0000000100000000ull & mask};
    const unsigned n = sizeof(values) / sizeof(values[0]), bytes = bits / 8, vec = bytes * ncomp;
    unsigned bad[3] = {0};
    for (unsigned k = 0; k < n; k++) {
        uint8_t in[32] = {0}, out[96] = {0};
        for (unsigned c = 0; c < ncomp; c++)
            memcpy(in + c * bytes, &values[(k + c) % n], bytes);
        if (!evaluate(bc, bc_size, name, in, vec, out, 3 * vec)) {
            failures++;
            return;
        }
        for (unsigned c = 0; c < ncomp; c++) {
            const uint64_t x = values[(k + c) % n];
            const uint64_t want[3] = {
                x ? (uint64_t)__builtin_ctzll(x) : bits,
                x ? (uint64_t)__builtin_clzll(x) - (64 - bits) : bits,
                (uint64_t)__builtin_popcountll(x),
            };
            for (unsigned op = 0; op < 3; op++) {
                uint64_t got = 0;
                memcpy(&got, out + op * vec + c * bytes, bytes);
                if (got != want[op] && !bad[op]++)
                    fprintf(stderr, "FAIL %s: %s(0x%llx) = %llu, want %llu\n", name, ops[op],
                            (unsigned long long)x, (unsigned long long)got, (unsigned long long)want[op]);
            }
        }
    }
    failures += !!bad[0] + !!bad[1] + !!bad[2];
}

/* x and round(x) as their IEEE encodings */
static const uint32_t round32[][2] = {
    {0x00000000, 0x00000000}, /* +0 */
    {0x80000000, 0x80000000}, /* -0 */
    {0x3e800000, 0x00000000}, /* 0.25 */
    {0xbe800000, 0x80000000}, /* -0.25 */
    {0x3effffff, 0x00000000}, /* just below 0.5 */
    {0x3f000000, 0x3f800000}, /* 0.5 */
    {0xbf000000, 0xbf800000}, /* -0.5 */
    {0xc0200000, 0xc0400000}, /* -2.5 */
    {0xc0100000, 0xc0000000}, /* -2.25 */
    {0x7f800000, 0x7f800000}, /* inf */
};
static const uint32_t round16[][2] = {
    {0x0000, 0x0000}, {0x8000, 0x8000}, {0x3400, 0x0000}, {0xb400, 0x8000}, {0x37ff, 0x0000},
    {0x3800, 0x3c00}, {0xb800, 0xbc00}, {0xc100, 0xc200}, {0xc080, 0xc000}, {0x7c00, 0x7c00},
};

static void check_round(const void *bc, size_t bc_size, const char *name, unsigned bytes, unsigned ncomp,
                        const uint32_t (*cases)[2], unsigned n) {
    unsigned bad = 0;
    for (unsigned k = 0; k < n; k++) {
        uint8_t in[16] = {0}, out[16] = {0};
        for (unsigned c = 0; c < ncomp; c++)
            memcpy(in + c * bytes, &cases[(k + c) % n][0], bytes);
        if (!evaluate(bc, bc_size, name, in, bytes * ncomp, out, bytes * ncomp)) {
            failures++;
            return;
        }
        for (unsigned c = 0; c < ncomp; c++) {
            uint32_t got = 0;
            memcpy(&got, out + c * bytes, bytes);
            if (got != cases[(k + c) % n][1] && !bad++)
                fprintf(stderr, "FAIL %s: round(0x%x) = 0x%x, want 0x%x\n", name, cases[(k + c) % n][0], got,
                        cases[(k + c) % n][1]);
        }
    }
    failures += !!bad;
}

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: %s AIRDIR\n", argv[0]);
        return 2;
    }
    char path[1024];
    snprintf(path, sizeof(path), "%s/values.bc", argv[1]);
    FILE *f = fopen(path, "rb");
    static uint8_t bc[1 << 20];
    const size_t size = f ? fread(bc, 1, sizeof(bc), f) : 0;
    if (!size) {
        fprintf(stderr, "cannot read %s\n", path);
        return 2;
    }
    fclose(f);
    glsl_type_singleton_init_or_ref();

    check_bits(bc, size, "bits_i8", 8, 1);
    check_bits(bc, size, "bits_i16", 16, 1);
    check_bits(bc, size, "bits_i32", 32, 1);
    check_bits(bc, size, "bits_i64", 64, 1);
    check_bits(bc, size, "bits_v4i8", 8, 4);
    check_bits(bc, size, "bits_v4i16", 16, 4);
    check_bits(bc, size, "bits_v2i32", 32, 2);
    check_bits(bc, size, "bits_v2i64", 64, 2);
    const unsigned n32 = sizeof(round32) / sizeof(round32[0]), n16 = sizeof(round16) / sizeof(round16[0]);
    check_round(bc, size, "round_f32", 4, 1, round32, n32);
    check_round(bc, size, "round_f16", 2, 1, round16, n16);
    check_round(bc, size, "round_v4f16", 2, 4, round16, n16);

    glsl_type_singleton_decref();
    if (failures)
        fprintf(stderr, "air values: %d failures\n", failures);
    else
        printf("air values: PASS\n");
    return failures != 0;
}
