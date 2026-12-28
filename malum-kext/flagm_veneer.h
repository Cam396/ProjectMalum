/* SPDX-License-Identifier: MIT
 *
 * Code that does what a CFINV or RMIF does, for a processor that has neither (FEAT_FlagM), and the branch to it.
 *
 * flagm_sites.h removes such an instruction where nobody reads its flags. Here is what to do with the others in a program
 * whose code the kernel may change: the instruction becomes a B to a veneer of up to FV_WORDS instructions, which ends with
 * a B to the instruction after it. That takes about 1.3 ns on a Cortex-A76, and the exception 83 (measured in a loop).
 *
 * The veneer needs one or two registers and cannot know which are free. It saves them below the red zone of 128 bytes that
 * Apple's ABI leaves to the program under its stack pointer, so SP has to be one, as it is in any thread that can take a
 * signal. Everything but NZCV is as before when it ends.
 *
 * Freestanding C (no libc, no globals): included by flagm_veneers.cpp and by tests/flagm_veneer_diff.c. */
#ifndef MALUM_FLAGM_VENEER_H
#define MALUM_FLAGM_VENEER_H

#include <stdint.h>

#define FV_WORDS 8u
#define FV_REACH 0x8000000 /* of a B, in bytes, both ways */

/* B from one address to another, or 0 if that is too far or not aligned. */
static inline uint32_t fv_branch(uint64_t from, uint64_t to) {
    const int64_t off = (int64_t)(to - from);
    if ((off & 3) != 0 || off < -(int64_t)FV_REACH || off >= (int64_t)FV_REACH) return 0u;
    return 0x14000000u | ((uint32_t)(off >> 2) & 0x3ffffffu);
}

/* Write to out the veneer at address `at` for the instruction w at address `site`. The number of words, or 0 if w is another
 * instruction, needs more than FV_WORDS, or the two are too far apart. */
static inline uint32_t flagm_veneer(uint32_t out[FV_WORDS], uint32_t w, uint64_t site, uint64_t at) {
    uint32_t n = 0u;
    if (w == 0xd500401fu) {     /* CFINV */
        out[n++] = 0xf8170ff0u; /* str x16, [sp, #-144]! */
        out[n++] = 0xd53b4210u; /* mrs x16, nzcv */
        out[n++] = 0xd2630210u; /* eor x16, x16, #1 << 29 */
        out[n++] = 0xd51b4210u; /* msr nzcv, x16 */
        out[n++] = 0xf84907f0u; /* ldr x16, [sp], #144 */
    } else if ((w & 0xffe07c10u) ==
               0xba000400u) { /* RMIF Xn, #shift, #mask: NZCV<mask> = ROR(Xn, shift)<mask> */
        const uint32_t xn = (w >> 5) & 31u, shift = (w >> 15) & 63u, mask = w & 15u;
        const uint32_t flags = xn == 16u ? 15u : 16u, copy = xn == 17u ? 15u : 17u;
        const uint32_t pair = copy << 10 | 31u << 5 | flags;
        out[n++] = 0xa9b70000u | pair;       /* stp flags, copy, [sp, #-144]! */
        out[n++] = 0xd53b4200u | flags;      /* mrs flags, nzcv */
        for (uint32_t low = 0u; low < 4u;) { /* each row of flags that lie side by side */
            uint32_t length = 0u, from = xn;
            while (low + length < 4u && (mask >> (low + length) & 1u) != 0u)
                ++length;
            if (length == 0u) {
                ++low;
                continue;
            }
            const uint32_t turn = (shift + low) & 63u;
            if (n + (turn != 0u ? 2u : 1u) + 3u > FV_WORDS) return 0u;
            if (turn != 0u) {
                out[n++] = 0x93c00000u | xn << 16 | turn << 10 | xn << 5 | copy; /* ror copy, Xn, #turn */
                from = copy;
            }
            /* bfi flags, from, #28 + low, #length */
            out[n++] = 0xb3400000u | (36u - low) << 16 | (length - 1u) << 10 | from << 5 | flags;
            low += length;
        }
        out[n++] = 0xd51b4200u | flags; /* msr nzcv, flags */
        out[n++] = 0xa8c90000u | pair;  /* ldp flags, copy, [sp], #144 */
    } else {
        return 0u;
    }
    out[n] = fv_branch(at + 4u * n, site + 4u);
    return out[n] != 0u ? n + 1u : 0u;
}

#endif /* MALUM_FLAGM_VENEER_H */
