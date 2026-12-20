/* SPDX-License-Identifier: MIT
 *
 * Host unit tests for FEAT_FlagM / FEAT_FlagM2 emulation (flagm_emulate.h)
 * against an independent reference derived directly from the Arm ARM pseudocode:
 *   - CFINV   (0xD500401F)
 *   - RMIF    Xn, #imm6, #mask   ((w & 0xFFE07C10) == 0xBA000400)
 *   - SETF8   Wn                 ((w & 0xFFFFFC1F) == 0x3A00080D)
 *   - SETF16  Wn                 ((w & 0xFFFFFC1F) == 0x3A00480D)
 *   - AXFLAG  (0xD500405F)
 *   - XAFLAG  (0xD500403F)
 *
 * Usage: test_flagm_emulate [RMIF_EXTRA_RANDOM]
 * Prints one line per section and "PASS" at the end; exits non-zero on the first mismatch.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "el0_translate.h"

typedef char arm_saved_state64_size_check[(sizeof(arm_saved_state64_t) == 0x124u) ? 1 : -1];


#define INSN_CFINV 0xD500401Fu
#define INSN_XAFLAG 0xD500403Fu
#define INSN_AXFLAG 0xD500405Fu
#define MASK_RMIF 0xFFE07C10u
#define MATCH_RMIF 0xBA000400u
#define MASK_SETF 0xFFFFFC1Fu
#define MATCH_SETF8 0x3A00080Du
#define MATCH_SETF16 0x3A00480Du

static uint64_t ctx_mem[0x350 / 8];
static uint64_t before[0x350 / 8];
#define CTX ((arm_saved_state64_t *)ctx_mem)

static uint64_t rng_state = 0x9e3779b97f4a7c15ULL;
static uint64_t rnd(void) {
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return rng_state * 2685821657736338717ULL;
}

/* --- Independent Arm ARM pseudocode reference (unpacked PSTATE.{N,Z,C,V} model) --- */

struct ref_nzcv {
    uint32_t n;
    uint32_t z;
    uint32_t c;
    uint32_t v;
};

static struct ref_nzcv unpack_nzcv(uint32_t cpsr) {
    struct ref_nzcv p;
    p.n = (cpsr >> 31) & 1u;
    p.z = (cpsr >> 30) & 1u;
    p.c = (cpsr >> 29) & 1u;
    p.v = (cpsr >> 28) & 1u;
    return p;
}

static uint32_t pack_nzcv(uint32_t base_cpsr, struct ref_nzcv p) {
    return (base_cpsr & 0x0fffffffu) | ((p.n & 1u) << 31) | ((p.z & 1u) << 30) | ((p.c & 1u) << 29) |
           ((p.v & 1u) << 28);
}

static uint64_t ref_read_x_or_xzr(const arm_saved_state64_t *ss, uint32_t rn) {
    if (rn < 29u) return ss->x[rn];
    if (rn == 29u) return ss->fp;
    if (rn == 30u) return ss->lr;
    return 0ULL; /* Register 31 is XZR/WZR (never SP) for RMIF, SETF8, SETF16 */
}

/* Arm ARM C6.2 CFINV: PSTATE.C = NOT(PSTATE.C); N, Z, V unchanged. */
static struct ref_nzcv ref_cfinv(struct ref_nzcv p) {
    p.c = p.c ? 0u : 1u;
    return p;
}

/* Arm ARM C6.2 AXFLAG:
 *   Z' = PSTATE.Z OR PSTATE.V
 *   C' = PSTATE.C AND NOT(PSTATE.V)
 *   PSTATE.<N,Z,C,V> = '0' : Z' : C' : '0' */
static struct ref_nzcv ref_axflag(struct ref_nzcv old_p) {
    struct ref_nzcv out;
    out.n = 0u;
    out.z = (old_p.z != 0u || old_p.v != 0u) ? 1u : 0u;
    out.c = (old_p.c != 0u && old_p.v == 0u) ? 1u : 0u;
    out.v = 0u;
    return out;
}

/* Arm ARM C6.2 XAFLAG:
 *   N' = NOT(PSTATE.C) AND NOT(PSTATE.Z)
 *   Z' = PSTATE.Z AND PSTATE.C
 *   C' = PSTATE.C OR PSTATE.Z
 *   V' = NOT(PSTATE.C) AND PSTATE.Z */
static struct ref_nzcv ref_xaflag(struct ref_nzcv old_p) {
    struct ref_nzcv out;
    out.n = (old_p.c == 0u && old_p.z == 0u) ? 1u : 0u;
    out.z = (old_p.z != 0u && old_p.c != 0u) ? 1u : 0u;
    out.c = (old_p.c != 0u || old_p.z != 0u) ? 1u : 0u;
    out.v = (old_p.c == 0u && old_p.z != 0u) ? 1u : 0u;
    return out;
}

/* Arm ARM C6.2 SETF8, SETF16:
 *   operand = X[n, 32]  (W[31] == WZR == 0)
 *   msb = (sz == 0) ? 7 : 15
 *   PSTATE.N = operand<msb>
 *   PSTATE.Z = (operand<msb:0> == 0) ? '1' : '0'
 *   PSTATE.C = unchanged
 *   PSTATE.V = operand<msb+1> EOR operand<msb> */
static struct ref_nzcv ref_setf(struct ref_nzcv p, uint64_t xn, uint32_t msb) {
    const uint32_t wn = (uint32_t)(xn & 0xffffffffULL);
    const uint32_t low_mask = (1u << (msb + 1u)) - 1u;
    const uint32_t sign_bit = (wn >> msb) & 1u;
    const uint32_t next_bit = (wn >> (msb + 1u)) & 1u;
    p.n = sign_bit;
    p.z = ((wn & low_mask) == 0u) ? 1u : 0u;
    p.v = next_bit ^ sign_bit;
    return p;
}

/* Arm ARM C6.2 RMIF:
 *   operand = X[n, 64]  (X[31] == XZR == 0)
 *   tmp = ROR(operand, UInt(imm6))  =>  tmp<k> == operand<(UInt(imm6) + k) MOD 64>
 *   if mask<3> == '1' then PSTATE.N = tmp<3>
 *   if mask<2> == '1' then PSTATE.Z = tmp<2>
 *   if mask<1> == '1' then PSTATE.C = tmp<1>
 *   if mask<0> == '1' then PSTATE.V = tmp<0> */
static uint32_t ref_bit64(uint64_t val, uint32_t pos_mod64) {
    return (uint32_t)((val >> (pos_mod64 & 63u)) & 1ULL);
}

static struct ref_nzcv ref_rmif(struct ref_nzcv p, uint64_t xn, uint32_t imm6, uint32_t mask4) {
    if ((mask4 & 8u) != 0u) p.n = ref_bit64(xn, imm6 + 3u);
    if ((mask4 & 4u) != 0u) p.z = ref_bit64(xn, imm6 + 2u);
    if ((mask4 & 2u) != 0u) p.c = ref_bit64(xn, imm6 + 1u);
    if ((mask4 & 1u) != 0u) p.v = ref_bit64(xn, imm6 + 0u);
    return p;
}

static int ref_is_flagm(uint32_t w) {
    return w == INSN_CFINV || w == INSN_AXFLAG || w == INSN_XAFLAG || (w & MASK_RMIF) == MATCH_RMIF ||
           (w & MASK_SETF) == MATCH_SETF8 || (w & MASK_SETF) == MATCH_SETF16;
}

static int ref_step(const arm_saved_state64_t *ss, uint32_t w, uint32_t *out_cpsr) {
    struct ref_nzcv p = unpack_nzcv(ss->cpsr);
    if (w == INSN_CFINV) {
        p = ref_cfinv(p);
    } else if (w == INSN_AXFLAG) {
        p = ref_axflag(p);
    } else if (w == INSN_XAFLAG) {
        p = ref_xaflag(p);
    } else if ((w & MASK_SETF) == MATCH_SETF8) {
        const uint32_t rn = (w >> 5) & 31u;
        p = ref_setf(p, ref_read_x_or_xzr(ss, rn), 7u);
    } else if ((w & MASK_SETF) == MATCH_SETF16) {
        const uint32_t rn = (w >> 5) & 31u;
        p = ref_setf(p, ref_read_x_or_xzr(ss, rn), 15u);
    } else if ((w & MASK_RMIF) == MATCH_RMIF) {
        const uint32_t imm6 = (w >> 15) & 63u;
        const uint32_t rn = (w >> 5) & 31u;
        const uint32_t mask4 = w & 15u;
        p = ref_rmif(p, ref_read_x_or_xzr(ss, rn), imm6, mask4);
    } else {
        return 0;
    }
    *out_cpsr = pack_nzcv(ss->cpsr, p);
    return 1;
}


/* --- Saved context helpers & invariance checks --- */

static void ctx_reset(uint32_t nzcv4, uint32_t cpsr_low28, uint64_t pc) {
    for (size_t i = 0; i < sizeof ctx_mem / sizeof ctx_mem[0]; ++i)
        ctx_mem[i] = rnd();
    *(uint32_t *)((uint8_t *)ctx_mem + CTX_NEON_FLAVOR_OFF) = ARM_NEON_SAVED_STATE64;
    CTX->flavor = 0x15u;
    CTX->pc = pc;
    CTX->cpsr = ((nzcv4 & 15u) << 28) | (cpsr_low28 & 0x0fffffffu);
}

/* Only ss->cpsr[31:28] and ss->pc may change; every GPR, SP, low CPSR bit and NEON slot must stay intact. */
static int rest_unchanged(void) {
    static uint64_t snap[0x350 / 8];
    memcpy(snap, ctx_mem, sizeof snap);
    ((arm_saved_state64_t *)snap)->cpsr = ((const arm_saved_state64_t *)before)->cpsr;
    ((arm_saved_state64_t *)snap)->pc = ((const arm_saved_state64_t *)before)->pc;
    return memcmp(snap, before, sizeof snap) == 0;
}

static unsigned long long total_checked = 0ULL;

static int run_and_verify_full(const char *tag, uint32_t w) {
    memcpy(before, ctx_mem, sizeof before);
    const uint64_t pc0 = CTX->pc;
    const uint32_t cpsr0 = CTX->cpsr;
    uint32_t want_cpsr = 0u;
    const int want_rc = ref_step(CTX, w, &want_cpsr);
    const int got_rc = flagm_emulate(CTX, w);
    ++total_checked;

    if (got_rc != want_rc) {
        fprintf(stderr, "MISMATCH %s (%#010x): got rc=%d, want rc=%d\n", tag, w, got_rc, want_rc);
        return 1;
    }
    if (!want_rc) {
        if (memcmp(ctx_mem, before, sizeof before) != 0) {
            fprintf(stderr, "MISMATCH %s (%#010x): unhandled word mutated saved state\n", tag, w);
            return 1;
        }
        return 0;
    }
    if (CTX->cpsr != want_cpsr || CTX->pc != pc0 + 4ULL || !rest_unchanged()) {
        fprintf(stderr,
                "MISMATCH %s (%#010x): cpsr0=%#010x pc0=%#llx -> got cpsr=%#010x pc=%#llx, "
                "want cpsr=%#010x pc=%#llx (rest_ok=%d)\n",
                tag, w, cpsr0, (unsigned long long)pc0, CTX->cpsr, (unsigned long long)CTX->pc, want_cpsr,
                (unsigned long long)(pc0 + 4ULL), rest_unchanged());
        return 1;
    }
    return 0;
}

/* Hand-computed golden test vectors pinned directly to the Arm ARM specifications. */
static int check_known(void) {
    static const struct {
        const char *name;
        uint32_t w;
        uint32_t rn;
        uint64_t xn;
        uint32_t nzcv_in;  /* 4-bit N:Z:C:V */
        uint32_t nzcv_out; /* 4-bit N:Z:C:V */
    } vecs[] = {
        /* CFINV: only C flips */
        {"cfinv 0000->0010", INSN_CFINV, 0u, 0ULL, 0x0u, 0x2u},
        {"cfinv 0010->0000", INSN_CFINV, 0u, 0ULL, 0x2u, 0x0u},
        {"cfinv 1101->1111", INSN_CFINV, 0u, 0ULL, 0xdu, 0xfu},
        {"cfinv 1111->1101", INSN_CFINV, 0u, 0ULL, 0xfu, 0xdu},

        /* AXFLAG on the 4 Arm FCMP outcomes + V=1 edge combinations */
        {"axflag EQ (0110->0110)", INSN_AXFLAG, 0u, 0ULL, 0x6u, 0x6u},
        {"axflag LT (1000->0000)", INSN_AXFLAG, 0u, 0ULL, 0x8u, 0x0u},
        {"axflag GT (0010->0010)", INSN_AXFLAG, 0u, 0ULL, 0x2u, 0x2u},
        {"axflag UO (0011->0100)", INSN_AXFLAG, 0u, 0ULL, 0x3u, 0x4u},
        {"axflag 1111->0100", INSN_AXFLAG, 0u, 0ULL, 0xfu, 0x4u},
        {"axflag 1001->0100", INSN_AXFLAG, 0u, 0ULL, 0x9u, 0x4u},

        /* XAFLAG inverse on the 4 external FP states + N/V-ignored checks */
        {"xaflag EQ (0110->0110)", INSN_XAFLAG, 0u, 0ULL, 0x6u, 0x6u},
        {"xaflag LT (0000->1000)", INSN_XAFLAG, 0u, 0ULL, 0x0u, 0x8u},
        {"xaflag GT (0010->0010)", INSN_XAFLAG, 0u, 0ULL, 0x2u, 0x2u},
        {"xaflag UO (0100->0011)", INSN_XAFLAG, 0u, 0ULL, 0x4u, 0x3u},
        {"xaflag 1001->1000", INSN_XAFLAG, 0u, 0ULL, 0x9u, 0x8u},
        {"xaflag 1101->0011", INSN_XAFLAG, 0u, 0ULL, 0xdu, 0x3u},

        /* SETF8 Wn: N=Wn<7>, Z=(Wn<7:0>==0), V=Wn<8>^Wn<7>, C unchanged */
        {"setf8 0x000 c=0", MATCH_SETF8 | (3u << 5), 3u, 0x000ULL, 0x9u, 0x4u},
        {"setf8 0x000 c=1", MATCH_SETF8 | (3u << 5), 3u, 0x000ULL, 0xbu, 0x6u},
        {"setf8 0x100 (Z=1,V=1)", MATCH_SETF8 | (4u << 5), 4u, 0x100ULL, 0x0u, 0x5u},
        {"setf8 0x07f (+127)", MATCH_SETF8 | (5u << 5), 5u, 0x07fULL, 0x2u, 0x2u},
        {"setf8 0x080 (+128 ovf)", MATCH_SETF8 | (6u << 5), 6u, 0x080ULL, 0x0u, 0x9u},
        {"setf8 0x180 (-128 ok)", MATCH_SETF8 | (7u << 5), 7u, 0x180ULL, 0x2u, 0xau},
        {"setf8 0x17f (-129 ovf)", MATCH_SETF8 | (8u << 5), 8u, 0x17fULL, 0x0u, 0x1u},
        {"setf8 0x1ff (-1 ok)", MATCH_SETF8 | (9u << 5), 9u, 0x1ffULL, 0x4u, 0x8u},
        {"setf8 dirty upper bits", MATCH_SETF8 | (29u << 5), 29u, 0xfffffffffffffe00ULL, 0x2u, 0x6u},
        {"setf8 WZR ignores SP", MATCH_SETF8 | (31u << 5), 31u, 0xffffffffffffffffULL, 0xau, 0x6u},

        /* SETF16 Wn: N=Wn<15>, Z=(Wn<15:0>==0), V=Wn<16>^Wn<15>, C unchanged */
        {"setf16 0x00000 c=0", MATCH_SETF16 | (10u << 5), 10u, 0x00000ULL, 0x9u, 0x4u},
        {"setf16 0x10000 (Z=1,V=1)", MATCH_SETF16 | (11u << 5), 11u, 0x10000ULL, 0x2u, 0x7u},
        {"setf16 0x07fff (+32767)", MATCH_SETF16 | (12u << 5), 12u, 0x07fffULL, 0x0u, 0x0u},
        {"setf16 0x08000 (+32768 ovf)", MATCH_SETF16 | (13u << 5), 13u, 0x08000ULL, 0x2u, 0xbu},
        {"setf16 0x18000 (-32768 ok)", MATCH_SETF16 | (14u << 5), 14u, 0x18000ULL, 0x0u, 0x8u},
        {"setf16 0x17fff (-32769 ovf)", MATCH_SETF16 | (15u << 5), 15u, 0x17fffULL, 0x2u, 0x3u},
        {"setf16 0x1ffff (-1 ok)", MATCH_SETF16 | (30u << 5), 30u, 0x1ffffULL, 0x7u, 0xau},
        {"setf16 dirty upper bits", MATCH_SETF16 | (0u << 5), 0u, 0xfffffffffffc0000ULL, 0x0u, 0x4u},
        {"setf16 WZR ignores SP", MATCH_SETF16 | (31u << 5), 31u, 0xffffffffffffffffULL, 0xdu, 0x4u},

        /* RMIF Xn, #imm6, #mask: ROR(Xn, imm6)<3:0> inserted under mask<3:0> into N,Z,C,V */
        {"rmif imm=0 mask=0xf", MATCH_RMIF | (0u << 15) | (1u << 5) | 0xfu, 1u, 0xaULL, 0x5u, 0xau},
        {"rmif imm=0 mask=0x0", MATCH_RMIF | (0u << 15) | (1u << 5) | 0x0u, 1u, 0xfULL, 0x5u, 0x5u},
        {"rmif imm=0 mask=0x5", MATCH_RMIF | (0u << 15) | (1u << 5) | 0x5u, 1u, 0x5ULL, 0xau, 0xfu},
        {"rmif imm=63 wraparound", MATCH_RMIF | (63u << 15) | (2u << 5) | 0xfu, 2u, 0x8000000000000005ULL,
         0x0u, 0xbu},
        {"rmif imm=61 wraparound", MATCH_RMIF | (61u << 15) | (2u << 5) | 0xfu, 2u, 0xa000000000000001ULL,
         0x0u, 0xd},
        {"rmif XZR ignores SP", MATCH_RMIF | (4u << 15) | (31u << 5) | 0xfu, 31u, 0xffffffffffffffffULL, 0xfu,
         0x0u},
    };

    for (size_t i = 0; i < sizeof vecs / sizeof vecs[0]; ++i) {
        ctx_reset(vecs[i].nzcv_in, 0x05a5a5a0u, 0x100000000ULL + 4ULL * i);
        CTX->sp = 0xffffffffffffffffULL;
        if (vecs[i].rn < 31u) set_reg(CTX, vecs[i].rn, vecs[i].xn);
        if (run_and_verify_full(vecs[i].name, vecs[i].w)) return 1;
        if (((CTX->cpsr >> 28) & 15u) != vecs[i].nzcv_out) {
            fprintf(stderr, "KNOWN %zu (%s): got nzcv=%#x, want %#x\n", i, vecs[i].name,
                    (CTX->cpsr >> 28) & 15u, vecs[i].nzcv_out);
            return 1;
        }
    }

    /* FlagM/FlagM2 are integer/PSTATE instructions and must work even without a NEON save area. */
    ctx_reset(0x5u, 0x00101000u, 0x100008000ULL);
    *(uint32_t *)((uint8_t *)ctx_mem + CTX_NEON_FLAVOR_OFF) = 0u;
    if (run_and_verify_full("cfinv without neon state", INSN_CFINV)) return 1;
    return 0;
}

/* Verify that unrelated, unallocated, near-miss, and other Tier-1/Tier-3 encodings return 0 without side effects,
 * and that no valid FlagM/FlagM2 encoding collides with any existing decoder in el0_translate.h. */
static int check_decode(void) {
    /* 1. Single-bit flips of every fixed bit in all 6 instructions. */
    static const struct {
        uint32_t base;
        uint32_t fixed_mask;
    } patterns[] = {
        {INSN_CFINV, 0xffffffffu},  {INSN_XAFLAG, 0xffffffffu}, {INSN_AXFLAG, 0xffffffffu},
        {MATCH_SETF8, MASK_SETF},   {MATCH_SETF16, MASK_SETF},  {MATCH_RMIF, MASK_RMIF},
    };
    for (size_t p = 0; p < sizeof patterns / sizeof patterns[0]; ++p) {
        for (uint32_t bit = 0; bit < 32u; ++bit) {
            const uint32_t m = 1u << bit;
            if ((patterns[p].fixed_mask & m) == 0u) continue;
            const uint32_t cand = patterns[p].base ^ m;
            if (ref_is_flagm(cand)) continue; /* e.g. flipping sz bit 14 turns SETF8 into SETF16 */
            ctx_reset(0xau, 0x01234560u, 0x100001000ULL);
            if (run_and_verify_full("single-bit-flip", cand)) return 1;
        }
    }

    /* 2. Explicit near-misses, reserved neighbours, base ARMv8.0 ops, and existing Malum shim opcodes. */
    static const uint32_t unrelated[] = {
        0x00000000u, 0xffffffffu,
        /* Nearby PSTATE / MSR immediate & hint encodings (differing only in op1/CRm/op2/Rt) */
        0xD503201Fu, /* NOP */
        0xD50330FFu, /* SB */
        0xD5033FDFu, /* ISB */
        0xD503403Fu, /* MSR SSBS, #0 (differs from XAFLAG 0xD500403F only in op1!) */
        0xD503413Fu, /* MSR SSBS, #1 */
        0xD503405Fu, /* MSR DIT, #0  (differs from AXFLAG 0xD500405F only in op1!) */
        0xD503415Fu, /* MSR DIT, #1 */
        0xD503409Fu, /* MSR TCO, #0 */
        0xD503419Fu, /* MSR TCO, #1 */
        0xD500409Fu, /* MSR PAN, #0 */
        0xD500419Fu, /* MSR PAN, #1 */
        0xD50045BFu, /* MSR SPSel, #5 */
        0xD50342DFu, /* MSR DAIFSet, #2 */
        0xD50342FFu, /* MSR DAIFClr, #2 */
        0xD500411Fu, /* CFINV with non-zero CRm (unallocated) */
        0xD500413Fu, /* XAFLAG with non-zero CRm (unallocated) */
        0xD500415Fu, /* AXFLAG with non-zero CRm (unallocated) */
        0xD500407Fu, /* op1=0, CRn=4, CRm=0, op2=3 (unallocated) */
        0xD500401Eu, /* CFINV with Rt=30 (unallocated) */
        0xD5004030u, /* XAFLAG with Rt=16 (unallocated) */
        0xD5004050u, /* AXFLAG with Rt=16 (unallocated) */
        0xD53B4200u, /* MRS X0, NZCV */
        0xD51B4200u, /* MSR NZCV, X0 */

        /* Unallocated SETF8 / SETF16 / RMIF neighbours & CCMP/CCMN/CSEL family */
        0xBA00080Du, /* sf=1 SETF8 (unallocated) */
        0xBA00480Du, /* sf=1 SETF16 (unallocated) */
        0x3A00880Du, /* SETF8 with bit 15 set (unallocated) */
        0x3A00C80Du, /* SETF16 with bit 15 set (unallocated) */
        0x3A000400u, /* sf=0 RMIF (unallocated) */
        0xBA000410u, /* RMIF with o2 bit 4 set (unallocated) */
        0xBA000000u, /* RMIF with bit 10 clear */
        0xBA000C00u, /* RMIF with bit 11 set */
        0xFA000400u, /* RMIF with op=1 */
        0x9A000400u, /* RMIF with S=0 */
        0xBA400000u, /* CCMN X0, X0, #0, EQ */
        0xFA400000u, /* CCMP X0, X0, #0, EQ */
        0x3A400000u, /* CCMN W0, W0, #0, EQ */
        0x7A400000u, /* CCMP W0, W0, #0, EQ */
        0xBA400800u, /* CCMN X0, #0, #0, EQ */
        0x9A800000u, /* CSEL X0, X0, X0, EQ */
        0x9A000000u, /* ADC X0, X0, X0 */
        0xDA000000u, /* SBC X0, X0, X0 */

        /* Existing shim encodings (FRINTTS, FJCVTZS, PAC, ECV, LDRAA, LRCPC2, SHA3) & base ARM64 */
        0x1E284000u, 0x1E684000u, 0x0E21E800u, 0x4E61F800u, 0x1E7E0000u,
        0xD65F0BFFu, 0xD65F0FFFu, 0xD65F03C0u, 0xDAC10000u, 0xDAC143E0u,
        0x9AC03000u, 0xD73F0800u, 0xD61F081Fu, 0xD53BE0C0u, 0xF8200400u,
        0x19000000u, 0xD9400000u, 0xCE000000u, 0xCE200000u, 0xCE608C00u,
        0xCE800000u, 0x91000400u, 0xB1000400u, 0xF1000400u, 0xF9400020u,
        0xF9000020u, 0x14000004u, 0x54000040u, 0x94000008u, 0xD4000001u,
    };
    for (size_t i = 0; i < sizeof unrelated / sizeof unrelated[0]; ++i) {
        ctx_reset(0x5u, 0x0fedcba0u, 0x100002000ULL);
        if (run_and_verify_full("unrelated", unrelated[i])) return 1;
    }

    /* All 30 non-0x0d low-5-bit siblings of SETF8 and SETF16 must return 0. */
    for (uint32_t low5 = 0; low5 < 32u; ++low5) {
        if (low5 == 0x0du) continue;
        ctx_reset(0x3u, 0x00abcdefu & 0x0ffffff0u, 0x100003000ULL);
        if (run_and_verify_full("setf8-low5-neighbour", (MATCH_SETF8 & ~31u) | low5)) return 1;
        if (run_and_verify_full("setf16-low5-neighbour", (MATCH_SETF16 & ~31u) | low5)) return 1;
    }

    /* 3. Systematic 16-bit prefix sweep across all 7 low-16-bit trigger suffixes (65536 * 7 = 458,752 words). */
    static const uint32_t suffixes[7] = {0x401fu, 0x403fu, 0x405fu, 0x080du, 0x480du, 0x0400u, 0x842fu};
    unsigned long claimed = 0ul;
    ctx_reset(0x6u, 0x013579b0u, 0x100004000ULL);
    memcpy(before, ctx_mem, sizeof before);
    for (uint32_t hi = 0; hi < 0x10000u; ++hi) {
        for (size_t si = 0; si < 7u; ++si) {
            const uint32_t w = (hi << 16) | suffixes[si];
            const int want = ref_is_flagm(w);
            const int got = flagm_emulate(CTX, w);
            ++total_checked;
            if (got != want) {
                fprintf(stderr, "DECODE sweep %#010x: got rc=%d, want %d\n", w, got, want);
                return 1;
            }
            if (!got) {
                if (memcmp(ctx_mem, before, sizeof before) != 0) {
                    fprintf(stderr, "DECODE sweep %#010x: mutated state on rc=0\n", w);
                    return 1;
                }
                continue;
            }
            ++claimed;
            memcpy(ctx_mem, before, sizeof before);
#ifdef HAVE_EL0_TRANSLATE_H
            {
                uint32_t repl = 0u;
                if (tier1_rewrite_word(w, &repl) || fp_fast_emulate(CTX, w) == SHIM_HANDLED ||
                    (w & 0xff200400u) == 0xf8200400u || (w & 0x3f200c00u) == 0x19000000u ||
                    (w & 0xff000000u) == 0xce000000u) {
                    fprintf(stderr, "DECODE %#010x collides with an existing shim decoder\n", w);
                    return 1;
                }
                memcpy(ctx_mem, before, sizeof before);
            }
#endif
        }
    }
    /* Exact expected matches: 1 CFINV + 1 XAFLAG + 1 AXFLAG + 1 SETF8 + 1 SETF16 + 32 RMIF(imm6 even) + 32 RMIF(imm6 odd) = 69 */
    if (claimed != 69ul) {
        fprintf(stderr, "DECODE sweep claimed %lu encodings, want 69\n", claimed);
        return 1;
    }

    /* 4. 200,000 pseudo-random 32-bit words across the full opcode space. */
    for (uint32_t i = 0; i < 200000u; ++i) {
        const uint32_t w = (uint32_t)rnd();
        const int want = ref_is_flagm(w);
        const int got = flagm_emulate(CTX, w);
        ++total_checked;
        if (got != want) {
            fprintf(stderr, "DECODE random %#010x: got rc=%d, want %d\n", w, got, want);
            return 1;
        }
        if (!got) {
            if (memcmp(ctx_mem, before, sizeof before) != 0) {
                fprintf(stderr, "DECODE random %#010x: mutated state on rc=0\n", w);
                return 1;
            }
        } else {
            memcpy(ctx_mem, before, sizeof before);
        }
    }
    return 0;
}

/* Zero-operand PSTATE instructions (CFINV, AXFLAG, XAFLAG): all 16 NZCV inputs x varied CPSR[27:0] & PCs. */
static int check_pstate_insn(const char *name, uint32_t insn, unsigned long *section_count) {
    static const uint32_t low_masks[4] = {0x00000000u, 0x0ffffff0u, 0x05555550u, 0x0aaaaaa0u};
    *section_count = 0ul;
    for (uint32_t nzcv = 0; nzcv < 16u; ++nzcv) {
        for (size_t mi = 0; mi < 8u; ++mi) {
            const uint32_t low = (mi < 4u) ? low_masks[mi] : ((uint32_t)rnd() & 0x0ffffff0u);
            const uint64_t pc = 0x100000000ULL + ((rnd() & 0xfffffffULL) << 2);
            ctx_reset(nzcv, low, pc);
            if (run_and_verify_full(name, insn)) return 1;
            ++(*section_count);
        }
    }
    return 0;
}

/* SETF8 Wn: every 9-bit value (0..511) x all 16 NZCV inputs, with both clean and dirty upper bits [63:9],
 * cycling all GPRs X0..X30 plus dedicated WZR (Rn=31) checks against non-zero SP. */
static int check_setf8(unsigned long *section_count) {
    *section_count = 0ul;
    for (uint32_t v9 = 0; v9 < 512u; ++v9) {
        for (uint32_t nzcv = 0; nzcv < 16u; ++nzcv) {
            for (uint32_t mode = 0; mode < 2u; ++mode) {
                const uint32_t rn = (v9 * 16u + nzcv + mode * 17u) % 31u; /* 0..30 including fp(29), lr(30) */
                const uint64_t upper =
                    (mode == 0u) ? 0ULL : (((v9 & 1u) ? 0xfffffffffffffe00ULL : (rnd() << 9)));
                const uint64_t xn = upper | (uint64_t)v9;
                ctx_reset(nzcv, (uint32_t)rnd() & 0x0ffffff0u, 0x100010000ULL + 4ULL * (*section_count));
                set_reg(CTX, rn, xn);
                if (run_and_verify_full("setf8", MATCH_SETF8 | (rn << 5))) return 1;
                ++(*section_count);
            }
        }
    }
    /* Exhaustive all-16-NZCV check for Rn=31 (WZR) with SP all-ones and random non-zero SP. */
    for (uint32_t nzcv = 0; nzcv < 16u; ++nzcv) {
        for (uint32_t sp_case = 0; sp_case < 4u; ++sp_case) {
            ctx_reset(nzcv, (uint32_t)rnd() & 0x0ffffff0u, 0x100090000ULL + 4ULL * nzcv);
            CTX->sp = (sp_case == 0u)   ? 0xffffffffffffffffULL
                      : (sp_case == 1u) ? 0x00000000000001ffULL
                      : (sp_case == 2u) ? 0x0000000000000080ULL
                                        : (rnd() | 0x1ffULL);
            if (run_and_verify_full("setf8-wzr", MATCH_SETF8 | (31u << 5))) return 1;
            ++(*section_count);
        }
    }
    return 0;
}

/* SETF16 Wn: every 17-bit value (0..131071) x all 16 NZCV inputs across X0..X30 (clean and dirty upper bits [63:17]),
 * plus dedicated WZR (Rn=31) checks over all 16 NZCV inputs. */
static int check_setf16(unsigned long *section_count) {
    *section_count = 0ul;
    ctx_reset(0u, 0x05a5a5a0u, 0x100100000ULL);
    memcpy(before, ctx_mem, sizeof before);

    for (uint32_t v17 = 0; v17 < (1u << 17); ++v17) {
        for (uint32_t nzcv = 0; nzcv < 16u; ++nzcv) {
            const uint32_t rn = (v17 + nzcv) % 31u; /* exercises x0..x28, fp(29), lr(30) */
            const uint64_t upper = ((v17 ^ nzcv) & 1u) ? ((rnd() << 17) | (1ULL << 17)) : 0ULL;
            const uint64_t xn = upper | (uint64_t)v17;
            const uint32_t low28 = ((v17 & 3u) == 0u) ? 0x0ffffff0u : ((uint32_t)rnd() & 0x0ffffff0u);
            const uint64_t pc0 = 0x100100000ULL + 4ULL * (*section_count);
            const uint32_t w = MATCH_SETF16 | (rn << 5);

            /* Periodically re-randomize full saved context and run full 0x350-byte memcmp check. */
            if (((v17 & 0xffu) == 0u && nzcv == 0u) || v17 == 0x07fffu || v17 == 0x08000u ||
                v17 == 0x10000u || v17 == 0x17fffu || v17 == 0x18000u || v17 == 0x1ffffu) {
                ctx_reset(nzcv, low28, pc0);
                set_reg(CTX, rn, xn);
                if (run_and_verify_full("setf16", w)) return 1;
                memcpy(before, ctx_mem, sizeof before);
                ++(*section_count);
                continue;
            }

            const uint64_t prev_reg = get_reg(CTX, rn);
            set_reg(CTX, rn, xn);
            set_reg((arm_saved_state64_t *)before, rn, xn);
            CTX->cpsr = (nzcv << 28) | low28;
            CTX->pc = pc0;

            uint32_t want_cpsr = 0u;
            (void)ref_step(CTX, w, &want_cpsr);
            const int rc = flagm_emulate(CTX, w);
            ++total_checked;
            ++(*section_count);

            if (rc != 1 || CTX->cpsr != want_cpsr || CTX->pc != pc0 + 4ULL || get_reg(CTX, rn) != xn) {
                fprintf(stderr,
                        "MISMATCH setf16 (%#010x) v17=%#x nzcv=%#x: got rc=%d cpsr=%#010x pc=%#llx, "
                        "want cpsr=%#010x pc=%#llx\n",
                        w, v17, nzcv, rc, CTX->cpsr, (unsigned long long)CTX->pc, want_cpsr,
                        (unsigned long long)(pc0 + 4ULL));
                return 1;
            }
            if ((v17 & 63u) == 63u && nzcv == 15u && !rest_unchanged()) {
                fprintf(stderr, "MISMATCH setf16 (%#010x): unexpected context mutation\n", w);
                return 1;
            }
            set_reg(CTX, rn, prev_reg);
            set_reg((arm_saved_state64_t *)before, rn, prev_reg);
        }
    }

    /* Exhaustive all-16-NZCV check for Rn=31 (WZR) with SP all-ones and varied non-zero SP. */
    for (uint32_t nzcv = 0; nzcv < 16u; ++nzcv) {
        for (uint32_t sp_case = 0; sp_case < 4u; ++sp_case) {
            ctx_reset(nzcv, (uint32_t)rnd() & 0x0ffffff0u, 0x102000000ULL + 4ULL * nzcv);
            CTX->sp = (sp_case == 0u)   ? 0xffffffffffffffffULL
                      : (sp_case == 1u) ? 0x000000000001ffffULL
                      : (sp_case == 2u) ? 0x0000000000008000ULL
                                        : (rnd() | 0x1ffffULL);
            if (run_and_verify_full("setf16-wzr", MATCH_SETF16 | (31u << 5))) return 1;
            ++(*section_count);
        }
    }
    return 0;
}

static uint64_t rotl64(uint64_t x, uint32_t s) {
    s &= 63u;
    return s == 0u ? x : ((x << s) | (x >> (64u - s)));
}

/* RMIF Xn, #imm6, #mask: every imm6 (0..63) x every mask (0..15) x all 16 NZCV inputs x sampled Xn
 * (fixed edge patterns, bit-63..0 wraparound patterns, 32/64-bit boundary patterns, pseudo-random Xn, and XZR). */
static int check_rmif(int extra_random, unsigned long *section_count) {
    static const uint64_t edge_xn[] = {
        0x0000000000000000ULL, 0xffffffffffffffffULL, 0x0000000000000001ULL, 0x8000000000000000ULL,
        0x8000000000000001ULL, 0x0000000080000000ULL, 0x0000000100000000ULL, 0xaaaaaaaaaaaaaaaaULL,
        0x5555555555555555ULL, 0x0123456789abcdefULL, 0xfedcba9876543210ULL, 0xf0f0f0f00f0f0f0fULL,
    };
    const size_t nedges = sizeof edge_xn / sizeof edge_xn[0];
    const size_t total_samples = nedges + 2u /* walking rotated nibbles */ + 1u /* XZR */ +
                                 (size_t)(extra_random > 0 ? extra_random : 0);

    *section_count = 0ul;
    ctx_reset(0u, 0x0a5a5a50u, 0x104000000ULL);
    memcpy(before, ctx_mem, sizeof before);

    for (uint32_t imm6 = 0; imm6 < 64u; ++imm6) {
        for (uint32_t mask = 0; mask < 16u; ++mask) {
            for (uint32_t nzcv = 0; nzcv < 16u; ++nzcv) {
                for (size_t si = 0; si < total_samples; ++si) {
                    uint32_t rn;
                    uint64_t xn;
                    if (si < nedges) {
                        rn = (uint32_t)((imm6 + mask + nzcv + si) % 31u);
                        xn = edge_xn[si];
                    } else if (si == nedges) {
                        rn = (uint32_t)((imm6 * 3u + mask + nzcv) % 31u);
                        xn = rotl64(0x5ULL, imm6); /* places 0101 into ROR(Xn, imm6)<3:0> */
                    } else if (si == nedges + 1u) {
                        rn = (uint32_t)((imm6 * 7u + mask + nzcv) % 31u);
                        xn = rotl64(0xaULL, imm6); /* places 1010 into ROR(Xn, imm6)<3:0> */
                    } else if (si == nedges + 2u) {
                        rn = 31u; /* XZR: must read 0 even with SP == all-ones */
                        xn = 0ULL;
                    } else {
                        rn = (uint32_t)(rnd() % 31u);
                        xn = rnd();
                    }

                    const uint32_t w = MATCH_RMIF | (imm6 << 15) | (rn << 5) | mask;
                    const uint32_t low28 = ((si & 3u) == 0u) ? 0x0ffffff0u : ((uint32_t)rnd() & 0x0ffffff0u);
                    const uint64_t pc0 = 0x104000000ULL + 4ULL * (*section_count);

                    if (rn == 31u || (nzcv == 0u && si == 0u)) {
                        ctx_reset(nzcv, low28, pc0);
                        CTX->sp = 0xffffffffffffffffULL;
                        if (rn < 31u) set_reg(CTX, rn, xn);
                        if (run_and_verify_full("rmif", w)) return 1;
                        memcpy(before, ctx_mem, sizeof before);
                        ++(*section_count);
                        continue;
                    }

                    const uint64_t prev_reg = get_reg(CTX, rn);
                    set_reg(CTX, rn, xn);
                    set_reg((arm_saved_state64_t *)before, rn, xn);
                    CTX->cpsr = (nzcv << 28) | low28;
                    CTX->pc = pc0;

                    uint32_t want_cpsr = 0u;
                    (void)ref_step(CTX, w, &want_cpsr);
                    const int rc = flagm_emulate(CTX, w);
                    ++total_checked;
                    ++(*section_count);

                    if (rc != 1 || CTX->cpsr != want_cpsr || CTX->pc != pc0 + 4ULL || get_reg(CTX, rn) != xn) {
                        fprintf(stderr,
                                "MISMATCH rmif (%#010x) imm6=%u mask=%#x nzcv=%#x xn=%#018llx: "
                                "got rc=%d cpsr=%#010x pc=%#llx, want cpsr=%#010x pc=%#llx\n",
                                w, imm6, mask, nzcv, (unsigned long long)xn, rc, CTX->cpsr,
                                (unsigned long long)CTX->pc, want_cpsr, (unsigned long long)(pc0 + 4ULL));
                        return 1;
                    }
                    set_reg(CTX, rn, prev_reg);
                    set_reg((arm_saved_state64_t *)before, rn, prev_reg);
                }
            }
        }
        if (!rest_unchanged()) {
            fprintf(stderr, "MISMATCH rmif imm6=%u: unexpected context mutation\n", imm6);
            return 1;
        }
    }
    return 0;
}

int main(int argc, char **argv) {
    const int rmif_random = argc > 1 ? atoi(argv[1]) : 4;
    unsigned long n_cfinv = 0, n_axflag = 0, n_xaflag = 0, n_setf8 = 0, n_setf16 = 0, n_rmif = 0;

    if (check_known()) return 1;
    printf("known values: ok\n");

    if (check_decode()) return 1;
    printf("decode: ok\n");

    if (check_pstate_insn("cfinv", INSN_CFINV, &n_cfinv)) return 1;
    printf("cfinv: ok (%lu cases)\n", n_cfinv);

    if (check_pstate_insn("axflag", INSN_AXFLAG, &n_axflag)) return 1;
    printf("axflag: ok (%lu cases)\n", n_axflag);

    if (check_pstate_insn("xaflag", INSN_XAFLAG, &n_xaflag)) return 1;
    printf("xaflag: ok (%lu cases)\n", n_xaflag);

    if (check_setf8(&n_setf8)) return 1;
    printf("setf8: ok (%lu cases)\n", n_setf8);

    if (check_setf16(&n_setf16)) return 1;
    printf("setf16: ok (%lu cases)\n", n_setf16);

    if (check_rmif(rmif_random, &n_rmif)) return 1;
    printf("rmif: ok (%lu cases)\n", n_rmif);

    printf("%llu checks matched the Arm ARM reference\nPASS\n", total_checked);
    return 0;
}
