/* SPDX-License-Identifier: MIT
 *
 * Host unit test for nep_emulate.h (x86 scalar FP results for Rosetta 2) on an x86-64 host.
 *
 * The reference is the host's own SSE unit: every case runs the real x86 instruction (addsd, minss, cmpltsd,
 * sqrtsd, cvtsd2ss, roundsd, ...) and compares all 128 bits of the destination and the MXCSR exception flags
 * with what nep_emulate produces from the marked AArch64 instruction Rosetta would have emitted for it: special
 * values and boundary cases first, then random operands in all four rounding modes.
 *
 * Usage: test_nep_emulate [RANDOM_CASES_PER_OP]
 * Prints one line per section and "PASS" at the end; exits non-zero on the first mismatch.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "el0_translate.h"

static uint64_t ctx_mem[0x350 / 8];
#define CTX ((arm_saved_state64_t *)ctx_mem)

static uint64_t rng_state = 0x243f6a8885a308d3ULL;
static uint64_t rnd(void) {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return rng_state * 2685821657736338717ULL;
}

/* ---------------- x86 side ---------------- */

typedef struct {
    uint64_t lo, hi;
} v128;

static uint32_t mxcsr_get(void) {
    uint32_t m;
    __asm__ volatile("stmxcsr %0" : "=m"(m));
    return m;
}
static void mxcsr_set(uint32_t m) {
    __asm__ volatile("ldmxcsr %0" : : "m"(m));
}

/* MXCSR flags -> FPSR flags (IE->IOC, ZE->DZC, OE->OFC, UE->UFC, PE->IXC; DE has no Arm equivalent). */
static uint32_t mx_to_fpsr(uint32_t m) {
    return ((m >> 0) & 1u) | (((m >> 2) & 1u) << 1) | (((m >> 3) & 1u) << 2) | (((m >> 4) & 1u) << 3) |
           (((m >> 5) & 1u) << 4);
}

/* MXCSR's FTZ and DAZ, FPCR.FZ on the other side. */
static int flush_to_zero;

#define X86_OP(name, text)                                                                                   \
    static v128 x86_##name(v128 d, v128 s, uint32_t rc, uint32_t *fl) {                                      \
        __attribute__((aligned(16))) v128 dd = d, ss = s;                                                    \
        mxcsr_set(0x1f80u | (rc << 13) | (flush_to_zero ? 0x8040u : 0u));                                    \
        __asm__ volatile("movdqa %0, %%xmm0\n\tmovdqa %1, %%xmm1\n\t" text "\n\tmovdqa %%xmm0, %0"           \
                         : "+m"(dd)                                                                          \
                         : "m"(ss)                                                                           \
                         : "xmm0", "xmm1");                                                                  \
        *fl = mx_to_fpsr(mxcsr_get());                                                                       \
        mxcsr_set(0x1f80u);                                                                                  \
        return dd;                                                                                           \
    }

X86_OP(addsd, "addsd %%xmm1, %%xmm0")
X86_OP(subsd, "subsd %%xmm1, %%xmm0")
X86_OP(mulsd, "mulsd %%xmm1, %%xmm0")
X86_OP(divsd, "divsd %%xmm1, %%xmm0")
X86_OP(minsd, "minsd %%xmm1, %%xmm0")
X86_OP(maxsd, "maxsd %%xmm1, %%xmm0")
X86_OP(addss, "addss %%xmm1, %%xmm0")
X86_OP(subss, "subss %%xmm1, %%xmm0")
X86_OP(mulss, "mulss %%xmm1, %%xmm0")
X86_OP(divss, "divss %%xmm1, %%xmm0")
X86_OP(minss, "minss %%xmm1, %%xmm0")
X86_OP(maxss, "maxss %%xmm1, %%xmm0")
X86_OP(cmpeqsd, "cmpeqsd %%xmm1, %%xmm0")
X86_OP(cmplesd, "cmplesd %%xmm1, %%xmm0")
X86_OP(cmpltsd, "cmpltsd %%xmm1, %%xmm0")
X86_OP(cmpeqss, "cmpeqss %%xmm1, %%xmm0")
X86_OP(cmpless, "cmpless %%xmm1, %%xmm0")
X86_OP(cmpltss, "cmpltss %%xmm1, %%xmm0")
/* One-source forms with the destination as the source, as Rosetta translates them in place (Rd == Rn). */
X86_OP(sqrtsd, "sqrtsd %%xmm0, %%xmm0")
X86_OP(sqrtss, "sqrtss %%xmm0, %%xmm0")
X86_OP(cvtsd2ss, "cvtsd2ss %%xmm0, %%xmm0")
X86_OP(cvtss2sd, "cvtss2sd %%xmm0, %%xmm0")
X86_OP(roundsd_n, "roundsd $8, %%xmm0, %%xmm0")
X86_OP(roundsd_m, "roundsd $9, %%xmm0, %%xmm0")
X86_OP(roundsd_p, "roundsd $10, %%xmm0, %%xmm0")
X86_OP(roundsd_z, "roundsd $11, %%xmm0, %%xmm0")
X86_OP(roundsd_x, "roundsd $4, %%xmm0, %%xmm0")
X86_OP(roundsd_i, "roundsd $12, %%xmm0, %%xmm0")
X86_OP(roundss_n, "roundss $8, %%xmm0, %%xmm0")
X86_OP(roundss_m, "roundss $9, %%xmm0, %%xmm0")
X86_OP(roundss_p, "roundss $10, %%xmm0, %%xmm0")
X86_OP(roundss_z, "roundss $11, %%xmm0, %%xmm0")
X86_OP(roundss_x, "roundss $4, %%xmm0, %%xmm0")
X86_OP(roundss_i, "roundss $12, %%xmm0, %%xmm0")

typedef v128 (*x86_fn)(v128, v128, uint32_t, uint32_t *);

/* ---------------- how the hook marks (rosetta_hook.c) ---------------- */

static uint32_t mark(uint32_t w) {
    if ((w & 0xffa00c00u) == 0x1e200800u) return ((w >> 12) & 15u) <= 5u ? w | 0x80000000u : w;
    if ((w & 0xffa07c00u) == 0x1e204000u) {
        const uint32_t rd = w & 31u, rn = (w >> 5) & 31u, opc = (w >> 15) & 63u;
        return rd == rn && rd < 16u && opc <= 15u && ((0xdf38u >> opc) & 1u) ? w | 0x80000000u : w;
    }
    if ((w & 0xdf20fc00u) == 0x5e20e400u) {
        const uint32_t rd = w & 31u, rm = (w >> 16) & 31u;
        if (rd != rm || rd >= 16u) return w;
        if (w & (1u << 29)) return (w & ~(1u << 29)) | 0x800u;
        return (w & (1u << 23)) ? w : w | 0x800000u;
    }
    if ((w & 0xdffffc00u) == 0x4ea1d800u) return w ^ 0x40400000u;
    if ((w & 0xdffffc00u) == 0x5ea1d800u) return w ^ 0x3000u;
    return w;
}

/* ---------------- harness ---------------- */

static int failures;

static void set_ctx(uint32_t rd, uint32_t rs, v128 d, v128 s) {
    memset(ctx_mem, 0, sizeof ctx_mem);
    *(uint32_t *)((uint8_t *)ctx_mem + CTX_NEON_FLAVOR_OFF) = ARM_NEON_SAVED_STATE64;
    for (uint32_t r = 0; r < 32; r++) {
        const uint64_t q[2] = {rnd(), rnd()};
        write_qreg(CTX, r, q);
    }
    const uint64_t qs[2] = {s.lo, s.hi}, qd[2] = {d.lo, d.hi};
    write_qreg(CTX, rs, qs);
    write_qreg(CTX, rd, qd);
    CTX->pc = 0x100000000ULL;
}

/* x86 op d, s (d is also the first source) as the marked form of `insn`. With out != NONE_REG the AArch64
 * destination is a third register (the VEX form vop out, d, s): it starts with unrelated bits. */
#define NONE_REG 99u
static void check3(const char *what, uint32_t insn, v128 d, v128 s, uint32_t rd, uint32_t rs, uint32_t out,
                   x86_fn ref, uint32_t fpcr_rmode) {
    static const uint32_t arm_to_x86_rc[4] = {0u, 2u, 1u, 3u};
    uint32_t xfl;
    const v128 want = ref(d, s, arm_to_x86_rc[fpcr_rmode], &xfl);
    set_ctx(rd, rs, d, s);
    if (out != NONE_REG) rd = out;
    *(uint32_t *)((uint8_t *)ctx_mem + CTX_FPCR_OFF) = fpcr_rmode << 22 | (flush_to_zero ? NEP_FPCR_FZ : 0u);
    const uint32_t m = mark(insn);
    if (m == insn || nep_decode(m) == NEP_NONE || nep_decode(insn) != NEP_NONE) {
        printf("FAIL %s: %08x not marked (%08x)\n", what, insn, m);
        failures++;
        return;
    }
    if (nep_emulate(CTX, m) != SHIM_HANDLED) {
        printf("FAIL %s: %08x unhandled\n", what, m);
        failures++;
        return;
    }
    uint64_t got[2];
    read_qreg(CTX, rd, got);
    const uint32_t gfl = *(uint32_t *)((uint8_t *)ctx_mem + CTX_FPSR_OFF);
    if (got[0] != want.lo || got[1] != want.hi || gfl != xfl || CTX->pc != 0x100000004ULL) {
        printf("FAIL %s rm%u: d=%016llx_%016llx s=%016llx_%016llx want %016llx_%016llx fl %02x got "
               "%016llx_%016llx "
               "fl %02x\n",
               what, fpcr_rmode, (unsigned long long)d.hi, (unsigned long long)d.lo, (unsigned long long)s.hi,
               (unsigned long long)s.lo, (unsigned long long)want.hi, (unsigned long long)want.lo, xfl,
               (unsigned long long)got[1], (unsigned long long)got[0], gfl);
        if (++failures > 20) exit(1);
    }
}

static void check(const char *what, uint32_t insn, v128 d, v128 s, uint32_t rd, uint32_t rs, x86_fn ref,
                  uint32_t fpcr_rmode) {
    check3(what, insn, d, s, rd, rs, NONE_REG, ref, fpcr_rmode);
}

static const uint64_t dvals[] = {
    0x0000000000000000ULL, 0x8000000000000000ULL, 0x3ff0000000000000ULL, 0xbff0000000000000ULL,
    0x3ff8000000000000ULL, 0x4008000000000000ULL, 0x4004000000000000ULL, 0xc004000000000000ULL,
    0x3fb999999999999aULL, 0x7fe1ccf385ebc8a0ULL, 0xffe1ccf385ebc8a0ULL, 0x7ff0000000000000ULL,
    0xfff0000000000000ULL, 0x7ff8000000000aaaULL, 0xfff8000000000cccULL, 0x7ff0000000000bbbULL,
    0xfff4000000000dddULL, 0x0000000000000001ULL, 0x8000000000000001ULL, 0x0010000000000000ULL,
    0x000fffffffffffffULL, 0x0000b8157268fdafULL, 0x4330000000000001ULL, 0xc32fffffffffffffULL,
    0x47efffffe0000000ULL, 0x380fffffffffffffULL, 0x36a0000000000000ULL, 0x3fe0000000000000ULL,
    0xbfe0000000000000ULL, 0x400c000000000000ULL,
};
static const uint32_t svals[] = {
    0x00000000u, 0x80000000u, 0x3f800000u, 0xbf800000u, 0x3fc00000u, 0x40400000u, 0x40200000u,
    0xc0200000u, 0x3dcccccdu, 0x7f7fffffu, 0xff7fffffu, 0x7f800000u, 0xff800000u, 0x7fc00aaau,
    0xffc00cccu, 0x7f800bbbu, 0xffa00dddu, 0x00000001u, 0x80000001u, 0x00800000u, 0x007fffffu,
    0x4b000001u, 0x3f000000u, 0xbf000000u, 0x40600000u, 0x4effffffu, 0x00400000u, 0x3eaaaaabu,
};
#define NDV (sizeof dvals / sizeof dvals[0])
#define NSV (sizeof svals / sizeof svals[0])

static v128 vec_d(uint64_t lo) {
    return (v128){lo, rnd()};
}
static v128 vec_s(uint32_t lo) {
    return (v128){(rnd() & 0xffffffff00000000ULL) | lo, rnd()};
}

/* Arm encodings: 2-source FP Rd, Rn, Rm; type 0 single, 1 double. */
static uint32_t fp2(uint32_t opc, int dbl, uint32_t rd, uint32_t rn, uint32_t rm) {
    return 0x1e200800u | ((uint32_t)dbl << 22) | (rm << 16) | (opc << 12) | (rn << 5) | rd;
}
static uint32_t fp1(uint32_t opc, int dbl, uint32_t rd, uint32_t rn) {
    return 0x1e204000u | ((uint32_t)dbl << 22) | (opc << 15) | (rn << 5) | rd;
}
/* FCMEQ (u=0 e=0), FCMGE (u=1 e=0), FCMGT (u=1 e=1), scalar. */
static uint32_t fcm(int u, int e, int dbl, uint32_t rd, uint32_t rn, uint32_t rm) {
    return 0x5e20e400u | ((uint32_t)u << 29) | ((uint32_t)e << 23) | ((uint32_t)dbl << 22) | (rm << 16) |
           (rn << 5) | rd;
}

static void section_binary(void) {
    static const struct {
        const char *name;
        uint32_t opc;
        x86_fn d, s;
    } ops[] = {
        {"mul", 0, x86_mulsd, x86_mulss}, {"div", 1, x86_divsd, x86_divss}, {"add", 2, x86_addsd, x86_addss},
        {"sub", 3, x86_subsd, x86_subss}, {"max", 4, x86_maxsd, x86_maxss}, {"min", 5, x86_minsd, x86_minss},
    };
    for (unsigned k = 0; k < sizeof ops / sizeof ops[0]; k++) {
        int before = failures;
        for (unsigned i = 0; i < NDV; i++)
            for (unsigned j = 0; j < NDV; j++) {
                const uint32_t rd = (uint32_t)(rnd() % 16u), rs = (uint32_t)((rd + 1u + rnd() % 15u) % 16u);
                check(ops[k].name, fp2(ops[k].opc, 1, rd, rd, rs), vec_d(dvals[i]), vec_d(dvals[j]), rd, rs,
                      ops[k].d, (uint32_t)(rnd() & 3u));
            }
        for (unsigned i = 0; i < NSV; i++)
            for (unsigned j = 0; j < NSV; j++) {
                const uint32_t rd = (uint32_t)(rnd() % 16u), rs = (uint32_t)((rd + 1u + rnd() % 15u) % 16u);
                check(ops[k].name, fp2(ops[k].opc, 0, rd, rd, rs), vec_s(svals[i]), vec_s(svals[j]), rd, rs,
                      ops[k].s, (uint32_t)(rnd() & 3u));
            }
        /* VEX forms (vaddsd out, d, s): the upper bits come from the first source, not the old destination. */
        for (unsigned i = 0; i < NDV; i++)
            for (unsigned j = 0; j < NDV; j += 3) {
                const uint32_t rd = (uint32_t)(rnd() % 16u), rs = (rd + 1u) % 16u, out = (rd + 2u) % 16u;
                check3(ops[k].name, fp2(ops[k].opc, 1, out, rd, rs), vec_d(dvals[i]), vec_d(dvals[j]), rd, rs,
                       out, ops[k].d, 0);
                check3(ops[k].name, fp2(ops[k].opc, 0, out, rd, rs), vec_s(svals[i % NSV]),
                       vec_s(svals[j % NSV]), rd, rs, out, ops[k].s, 0);
            }
        if (failures == before) printf("%ssd/%sss: ok\n", ops[k].name, ops[k].name);
    }
}

static void section_compare(void) {
    static const struct {
        const char *name;
        int u, e;
        x86_fn d, s;
    } ops[] = {
        {"cmpeq", 0, 0, x86_cmpeqsd, x86_cmpeqss},
        {"cmple", 1, 0, x86_cmplesd, x86_cmpless}, /* x86 d <= s is FCMGE d, s, d */
        {"cmplt", 1, 1, x86_cmpltsd, x86_cmpltss},
    };
    for (unsigned k = 0; k < 3; k++) {
        int before = failures;
        for (unsigned i = 0; i < NDV; i++)
            for (unsigned j = 0; j < NDV; j++) {
                const uint32_t rd = (uint32_t)(rnd() % 16u), rs = (uint32_t)((rd + 1u + rnd() % 15u) % 16u);
                check(ops[k].name, fcm(ops[k].u, ops[k].e, 1, rd, rs, rd), vec_d(dvals[i]), vec_d(dvals[j]),
                      rd, rs, ops[k].d, 0);
            }
        for (unsigned i = 0; i < NSV; i++)
            for (unsigned j = 0; j < NSV; j++) {
                const uint32_t rd = (uint32_t)(rnd() % 16u), rs = (uint32_t)((rd + 1u + rnd() % 15u) % 16u);
                check(ops[k].name, fcm(ops[k].u, ops[k].e, 0, rd, rs, rd), vec_s(svals[i]), vec_s(svals[j]),
                      rd, rs, ops[k].s, 0);
            }
        if (failures == before) printf("%ssd/%sss: ok\n", ops[k].name, ops[k].name);
    }
}

static void section_unary(void) {
    static const struct {
        const char *name;
        uint32_t opc;
        int dbl;
        x86_fn f;
    } ops[] = {
        {"sqrtsd", 3, 1, x86_sqrtsd},        {"sqrtss", 3, 0, x86_sqrtss},
        {"cvtsd2ss", 4, 1, x86_cvtsd2ss},    {"cvtss2sd", 5, 0, x86_cvtss2sd},
        {"roundsd 8", 8, 1, x86_roundsd_n},  {"roundsd 9", 10, 1, x86_roundsd_m},
        {"roundsd 10", 9, 1, x86_roundsd_p}, {"roundsd 11", 11, 1, x86_roundsd_z},
        {"roundsd 4", 14, 1, x86_roundsd_x}, {"roundsd 12", 15, 1, x86_roundsd_i},
        {"roundss 8", 8, 0, x86_roundss_n},  {"roundss 9", 10, 0, x86_roundss_m},
        {"roundss 10", 9, 0, x86_roundss_p}, {"roundss 11", 11, 0, x86_roundss_z},
        {"roundss 4", 14, 0, x86_roundss_x}, {"roundss 12", 15, 0, x86_roundss_i},
    };
    for (unsigned k = 0; k < sizeof ops / sizeof ops[0]; k++) {
        int before = failures;
        const unsigned n = ops[k].dbl ? NDV : NSV;
        for (unsigned i = 0; i < n; i++)
            for (uint32_t rm = 0; rm < 4; rm++) {
                const uint32_t rd = (uint32_t)(rnd() % 16u);
                const v128 d = ops[k].dbl ? vec_d(dvals[i]) : vec_s(svals[i]);
                check(ops[k].name, fp1(ops[k].opc, ops[k].dbl, rd, rd), d, d, rd, rd, ops[k].f, rm);
            }
        if (failures == before) printf("%s: ok\n", ops[k].name);
    }
}

static int is_marker(uint32_t w) {
    uint64_t v[2] = {0, 0};
    return nep_decode(w) != NEP_NONE || nep_estimate_regs(w, v);
}

static void section_decode(void) {
    int before = failures;
    /* What the hook must leave alone. */
    const uint32_t keep[] = {
        fp2(6, 1, 0, 0, 1),      /* FMAXNM */
        fp2(7, 1, 0, 0, 1),      /* FMINNM */
        fp2(8, 1, 0, 0, 1),      /* FNMUL */
        fp1(0, 1, 0, 0),         /* FMOV */
        fp1(1, 1, 0, 0),         /* FABS */
        fp1(2, 1, 0, 0),         /* FNEG */
        fp1(3, 1, 24, 0),        /* FSQRT into a temporary */
        fp1(3, 1, 16, 16),       /* Rd == Rn but not an XMM register */
        fp1(12, 1, 1, 2),        /* FRINTA, Rd != Rn */
        fcm(0, 0, 1, 1, 0, 2),   /* FCMEQ with Rd != Rm */
        fcm(1, 1, 1, 24, 0, 24), /* Rd == Rm but a temporary */
        0x1ee02800u,             /* half-precision FADD */
        0x4e60d400u,             /* vector FADD */
        0x9e670120u,             /* FMOV d0, x9 */
        0x1e7e0000u,             /* FJCVTZS */
    };
    for (unsigned i = 0; i < sizeof keep / sizeof keep[0]; i++)
        if (mark(keep[i]) != keep[i]) {
            printf("FAIL decode: %08x marked\n", keep[i]);
            failures++;
        }
    /* FCVT to its own precision is UNALLOCATED already: decoded as nothing. */
    if (nep_decode(fp1(4, 0, 0, 0) | 0x80000000u) != NEP_NONE ||
        nep_decode(fp1(5, 1, 0, 0) | 0x80000000u) != NEP_NONE) {
        printf("FAIL decode: FCVT to own precision\n");
        failures++;
    }
    /* Every word the hook changes decodes as a marker (except FCVT to its own precision, which Rosetta never
     * emits), and a marker is never changed again. Words are drawn near the FP encodings so most hit a rule. */
    static const uint32_t bases[] = {0x1e200800u, 0x1e204000u, 0x5e20e400u, 0x4ea1d800u, 0x00000000u};
    static const uint32_t spread[] = {0x0040f3ffu, 0x005f83ffu, 0x20df03ffu, 0x304133ffu, 0xffffffffu};
    for (int i = 0; i < 2000000; i++) {
        const unsigned k = (unsigned)(rnd() % 5u);
        const uint32_t w = bases[k] | ((uint32_t)rnd() & spread[k]);
        const uint32_t m = mark(w);
        const int own_precision =
            (w & 0xffa07c00u) == 0x1e204000u &&
            ((((w >> 15) & 63u) == 4u && !(w & 0x400000u)) || (((w >> 15) & 63u) == 5u && (w & 0x400000u)));
        if ((m != w && !is_marker(m) && !own_precision) || (m != w && mark(m) != m) ||
            (m != w && is_marker(w))) {
            printf("FAIL decode: %08x -> %08x\n", w, m);
            failures++;
            break;
        }
    }
    /* nep_emulate leaves the state alone for words it does not own. */
    set_ctx(0, 1, vec_d(dvals[2]), vec_d(dvals[3]));
    uint64_t snap[0x350 / 8];
    memcpy(snap, ctx_mem, sizeof snap);
    if (nep_emulate(CTX, fp2(2, 1, 0, 0, 1)) != SHIM_UNHANDLED ||
        nep_emulate(CTX, 0xd503201fu) != SHIM_UNHANDLED || memcmp(snap, ctx_mem, sizeof snap) != 0) {
        printf("FAIL decode: unowned word changed state\n");
        failures++;
    }
    *(uint32_t *)((uint8_t *)ctx_mem + CTX_NEON_FLAVOR_OFF) = 0;
    if (nep_emulate(CTX, mark(fp2(2, 1, 0, 0, 1))) != SHIM_UNHANDLED) {
        printf("FAIL decode: no NEON state handled\n");
        failures++;
    }
    if (failures == before) printf("decode: ok\n");
}

/* Random operands: mostly finite values with exponents near each other, near the subnormal and overflow
 * thresholds, or anywhere; sometimes raw bits. */
static uint64_t rnd_val(int dbl, uint64_t near) {
    const int p = dbl ? 53 : 24, ebits = dbl ? 11 : 8, emax = (1 << ebits) - 1;
    const uint64_t frac = rnd() & ((1ULL << (p - 1)) - 1u);
    const uint64_t sign = (rnd() & 1u) ? (dbl ? 1ULL << 63 : 1ULL << 31) : 0u;
    int e;
    switch (rnd() % 6u) {
    case 0:
        return dbl ? rnd() : rnd() & 0xffffffffu;
    case 1:
        e = (int)(rnd() % 4u);
        break; /* subnormal and just above */
    case 2:
        e = emax - 1 - (int)(rnd() % 3u);
        break; /* largest finite */
    case 3:
        e = (int)((near >> (p - 1)) & (uint64_t)emax) + (int)(rnd() % 5u) - 2;
        break; /* near the other */
    case 4:
        e = (emax >> 1) + (int)(rnd() % 60u) - 30;
        break;
    default:
        e = (int)(rnd() % (uint64_t)emax);
        break;
    }
    if (e < 0) e = 0;
    if (e > emax - 1) e = emax - 1;
    uint64_t f = frac;
    if (rnd() % 4u == 0u) f &= ~((1ULL << (rnd() % (uint64_t)(p - 1))) - 1u); /* short significands */
    return sign | ((uint64_t)e << (p - 1)) | f;
}

static void section_random(long n) {
    static const struct {
        const char *name;
        uint32_t opc;
        x86_fn d, s;
    } bin[] = {
        {"mul", 0, x86_mulsd, x86_mulss}, {"div", 1, x86_divsd, x86_divss}, {"add", 2, x86_addsd, x86_addss},
        {"sub", 3, x86_subsd, x86_subss}, {"max", 4, x86_maxsd, x86_maxss}, {"min", 5, x86_minsd, x86_minss},
    };
    static const struct {
        const char *name;
        uint32_t opc;
        int dbl;
        x86_fn f;
    } un[] = {
        {"sqrtsd", 3, 1, x86_sqrtsd},        {"sqrtss", 3, 0, x86_sqrtss},
        {"cvtsd2ss", 4, 1, x86_cvtsd2ss},    {"cvtss2sd", 5, 0, x86_cvtss2sd},
        {"roundsd 4", 14, 1, x86_roundsd_x}, {"roundss 4", 14, 0, x86_roundss_x},
        {"roundsd 8", 8, 1, x86_roundsd_n},  {"roundss 9", 10, 0, x86_roundss_m},
    };
    int before = failures;
    for (unsigned k = 0; k < sizeof bin / sizeof bin[0]; k++)
        for (long i = 0; i < n; i++) {
            const int dbl = (int)(i & 1);
            const uint64_t a = rnd_val(dbl, 0x3ff0000000000000ULL), b = rnd_val(dbl, a);
            const uint32_t rd = (uint32_t)(rnd() % 16u), rs = (rd + 1u + (uint32_t)(rnd() % 15u)) % 16u;
            check(bin[k].name, fp2(bin[k].opc, dbl, rd, rd, rs), dbl ? vec_d(a) : vec_s((uint32_t)a),
                  dbl ? vec_d(b) : vec_s((uint32_t)b), rd, rs, dbl ? bin[k].d : bin[k].s,
                  (uint32_t)(rnd() & 3u));
        }
    for (unsigned k = 0; k < sizeof un / sizeof un[0]; k++)
        for (long i = 0; i < n / 2; i++) {
            const int dbl = un[k].dbl;
            const uint64_t a = rnd_val(dbl, dbl ? 0x4330000000000000ULL : 0x4b000000u);
            const uint32_t rd = (uint32_t)(rnd() % 16u);
            const v128 d = dbl ? vec_d(a) : vec_s((uint32_t)a);
            check(un[k].name, fp1(un[k].opc, dbl, rd, rd), d, d, rd, rd, un[k].f, (uint32_t)(rnd() & 3u));
        }
    /* FRINTA (ties away from zero) has no x86 instruction; C's round() is the reference. */
    for (long i = 0; i < n; i++) {
        const int dbl = (int)(i & 1);
        const uint64_t a = rnd_val(dbl, dbl ? 0x4330000000000000ULL : 0x4b000000u);
        uint32_t fl = 0;
        const uint64_t got = nep_unary(12u, a, NEP_RN, dbl, &fl);
        uint64_t want;
        if (nep_is_nan(a, dbl)) {
            want = nep_quiet(a, dbl);
        } else if (dbl) {
            double x, r;
            memcpy(&x, &a, 8);
            r = round(x);
            memcpy(&want, &r, 8);
        } else {
            float x, r;
            uint32_t a32 = (uint32_t)a, w32;
            memcpy(&x, &a32, 4);
            r = roundf(x);
            memcpy(&w32, &r, 4);
            want = w32;
        }
        if (got != want || (fl & ~NEP_IOC) != 0u) {
            printf("FAIL frinta %016llx: want %016llx got %016llx fl %02x\n", (unsigned long long)a,
                   (unsigned long long)want, (unsigned long long)got, fl);
            if (++failures > 20) exit(1);
        }
    }
    if (failures == before) printf("random (%ld per operation): ok\n", n);
}

/* ucomisd: FCMP's NZCV, then the shim's AXFLAG for a translated thread (flagm_emulate followed by
 * nep_axflag_keep_unordered), read as the patched translator reads it: ZF = Z, CF = NOT C, PF = V. */
static void section_ucomisd(void) {
    static const uint64_t vals[] = {
        0,
        0x8000000000000000ULL,
        0x3ff0000000000000ULL,
        0xbff0000000000000ULL,
        0x7ff0000000000000ULL,
        0xfff0000000000000ULL,
        0x7ff8000000000000ULL,
        0xfff8000000000001ULL,
        0x7ff0000000000001ULL,
        1,
        0x7fefffffffffffffULL,
        0xc000000000000000ULL,
    };
    const int nv = (int)(sizeof vals / sizeof vals[0]);
    int before = failures;
    for (int i = 0; i < nv; i++) {
        for (int j = 0; j < nv; j++) {
            double a, b;
            memcpy(&a, &vals[i], 8);
            memcpy(&b, &vals[j], 8);
            uint64_t fl;
            __asm__ volatile("ucomisd %2, %1\n\tpushfq\n\tpopq %0" : "=r"(fl) : "x"(a), "x"(b) : "cc");
            const uint32_t want = (uint32_t)(fl & 0x45u); /* ZF PF CF */
            const uint32_t nzcv = (isnan(a) || isnan(b)) ? 0x3u : a == b ? 0x6u : a < b ? 0x8u : 0x2u;
            for (uint32_t old_low = 0; old_low < 2; old_low++) {
                memset(ctx_mem, 0, sizeof ctx_mem);
                CTX->cpsr = (nzcv << 28) | (old_low ? 0x3c5u : 0u);
                const uint32_t before_cpsr = CTX->cpsr;
                if (!flagm_emulate(CTX, NEP_AXFLAG)) {
                    printf("ucomisd: AXFLAG not emulated\n");
                    failures++;
                    return;
                }
                nep_axflag_keep_unordered(CTX, before_cpsr);
                const uint32_t f = CTX->cpsr >> 28;
                const uint32_t got = ((f >> 2) & 1u) << 6 | ((f & 1u) << 2) | (((f >> 1) & 1u) ^ 1u);
                if (got != want || (CTX->cpsr & 0x0fffffffu) != (before_cpsr & 0x0fffffffu) ||
                    (f & 8u) != 0u || CTX->pc != 4u) {
                    printf("ucomisd %016llx, %016llx: x86 flags %02x, emulated %02x (cpsr %08x)\n",
                           (unsigned long long)vals[i], (unsigned long long)vals[j], want, got, CTX->cpsr);
                    failures++;
                }
            }
        }
    }
    if (failures == before) printf("ucomisd PF: ok\n");
}

static uint64_t fnv(uint64_t h, uint32_t v) {
    return (h ^ v) * 0x100000001b3ULL;
}

/* rcpps and rsqrtps. Every CPU maker has its own estimates, so the reference is an M1 under Rosetta: a hash of its
 * results for every fraction (two exponents for the square root), and its results at the edges. */
static void section_estimates(void) {
    int before = failures;
    uint64_t h = 0xcbf29ce484222325ULL;
    for (uint32_t v = 0x3f800000u; v < 0x40000000u; v++)
        h = fnv(h, nep_rcp_estimate(v));
    for (uint32_t v = 0x3f800000u; v < 0x40800000u; v++)
        h = fnv(h, nep_rsqrt_estimate(v));
    if (h != 0x8672a20d7be2a325ULL) {
        printf("FAIL estimates: hash %016llx\n", (unsigned long long)h);
        failures++;
    }
    static const uint32_t edges[][3] = {
        /* input, rcpps, rsqrtps */
        {0x00000000u, 0x7f800000u, 0x7f800000u}, {0x80000000u, 0xff800000u, 0xff800000u},
        {0x007fffffu, 0x7f800000u, 0x7f800000u}, {0x807fffffu, 0xff800000u, 0xff800000u},
        {0x00800000u, 0x7e7ff800u, 0x5f000000u}, {0x80800000u, 0xfe7ff800u, 0xffc00000u},
        {0x7e800000u, 0x00000000u, 0x20000000u}, {0xfe800000u, 0x80000000u, 0xffc00000u},
        {0x7f800000u, 0x00000000u, 0x00000000u}, {0xff800000u, 0x80000000u, 0xffc00000u},
        {0x7f800001u, 0x7fc00001u, 0x7fc00001u}, {0xffc12345u, 0xffc12345u, 0xffc12345u},
    };
    const unsigned n = sizeof edges / sizeof edges[0];
    for (unsigned i = 0; i < n; i++) {
        for (uint32_t form = 0; form < 4; form++) { /* FRECPE, FRSQRTE; Vd.4S, Sd */
            const uint32_t rd = (uint32_t)(rnd() & 31u), rn = (uint32_t)(rnd() & 31u), root = form & 1u;
            const uint32_t w = ((form & 2u) ? 0x5ea1d800u : 0x4ea1d800u) | root << 29 | rn << 5 | rd;
            uint32_t in[4], want[4] = {0, 0, 0, 0};
            v128 v;
            for (unsigned k = 0; k < 4; k++) {
                in[k] = edges[(i + k) % n][0];
                if (k == 0 || !(form & 2u)) want[k] = edges[(i + k) % n][1 + root];
            }
            memcpy(&v, in, 16);
            set_ctx(rd, rn, v, v);
            uint64_t got[2];
            if (mark(w) == w || nep_emulate(CTX, w) != SHIM_UNHANDLED ||
                nep_emulate(CTX, mark(w)) != SHIM_HANDLED) {
                printf("FAIL estimates: %08x not marked or not handled\n", w);
                failures++;
                continue;
            }
            read_qreg(CTX, rd, got);
            if (memcmp(got, want, 16) != 0 || CTX->pc != 0x100000004ULL ||
                *(uint32_t *)((uint8_t *)ctx_mem + CTX_FPSR_OFF) != 0u) {
                printf("FAIL estimates: %08x of %08x gives %016llx_%016llx\n", w, in[0],
                       (unsigned long long)got[1], (unsigned long long)got[0]);
                failures++;
            }
        }
    }
    if (failures == before) printf("estimates: ok\n");
}

/* AFPCR_EL0 as ldmxcsr and stmxcsr use it. */
static void section_afpcr(void) {
    static const struct {
        uint64_t afpcr, fpcr;
        uint32_t old, next, want;
        uint64_t pc;
    } writes[] = {
        {3, 0x00400000u, 0, 0xd51b4402u, 0x01400000u, 8},           /* both on, and MSR FPCR, X2 */
        {3, 0x00400000u, 0x01800000u, 0xd51b4402u, 0x01400000u, 8}, /* only the rounding mode changes */
        {1, 0, 0x01000000u, 0xd51b4402u, 0, 8},                     /* DAZ alone */
        {2, 0, 0x01000000u, 0xd51b4402u, 0, 8},                     /* FTZ alone */
        {0, 0x00c00000u, 0x01000000u, 0xd51b4402u, 0x00c00000u, 8}, /* off */
        {3, 0x00400000u, 0x00800000u, 0xd65f03c0u, 0x01800000u, 4}, /* followed by RET */
        {0, 0x00400000u, 0x01800000u, 0, 0x00800000u, 4},           /* at the end of a page */
    };
    int before = failures;
    volatile uint32_t *fpcr = (volatile uint32_t *)((uint8_t *)ctx_mem + CTX_FPCR_OFF);
    for (unsigned i = 0; i < sizeof writes / sizeof writes[0]; i++) {
        set_ctx(0, 1, vec_d(0), vec_d(0));
        CTX->pc = 0;
        *fpcr = writes[i].old;
        set_reg(CTX, 1, writes[i].afpcr);
        set_reg(CTX, 2, writes[i].fpcr);
        const int done = nep_afpcr(CTX, 0xd51ef2a1u, writes[i].next); /* MSR AFPCR_EL0, X1 */
        if (done != SHIM_HANDLED || *fpcr != writes[i].want || CTX->pc != writes[i].pc) {
            printf("FAIL afpcr write %u: fpcr %08x pc %llx\n", i, *fpcr, (unsigned long long)CTX->pc);
            failures++;
        }
        const uint64_t bits = (writes[i].want & NEP_FPCR_FZ) ? 3u : 0u;
        if (nep_afpcr(CTX, 0xd53ef2a3u, 0) != SHIM_HANDLED ||
            get_reg(CTX, 3) != bits) { /* MRS X3, AFPCR_EL0 */
            printf("FAIL afpcr read %u\n", i);
            failures++;
        }
    }
    if (nep_afpcr(CTX, 0xd51b4402u, 0) != SHIM_UNHANDLED) failures++;
    if (failures == before) printf("afpcr: ok\n");
}

int main(int argc, char **argv) {
    const long n = argc > 1 ? strtol(argv[1], NULL, 0) : 100000;
    section_ucomisd();
    section_decode();
    section_binary();
    section_compare();
    section_unary();
    section_estimates();
    section_random(n);
    section_afpcr();
    printf("flush to zero:\n");
    flush_to_zero = 1;
    section_binary();
    section_compare();
    section_unary();
    section_random(n);
    if (failures) {
        printf("FAILED (%d)\n", failures);
        return 1;
    }
    printf("PASS\n");
    return 0;
}
