/* SPDX-License-Identifier: MIT
 *
 * FRINT32Z in code that JavaScriptCore generates. For each number that has to be an integer (Math.floor, an index) it asks whether
 * the number was one already:
 *
 *     fcvtzs   Wn, Da        (or fcvtns)
 *     frint32z Ds, Da
 *     fcmp     Da, Ds
 *     b.ne     somewhere else
 *
 * A Cortex-A76 has no FRINT32Z, and the exception for it takes 120 ns. Here SCVTF Ds, Wn does as well: Da is Ds after both if Da is
 * an integer in the range of int32_t, and after neither if not (a fraction, out of range, NaN). JavaScriptCore itself uses it for
 * processors without FEAT_FRINTTS. Ds has another value if Da is -0 or the branch is taken; it is for the comparison only.
 *
 * Freestanding C (no libc, no globals): included by the EL1 shim and by tests/frint_site_diff.c. */
#ifndef MALUM_FRINT_SITE_H
#define MALUM_FRINT_SITE_H

#include <stdint.h>

/* What to put in the place of the FRINT32Z at p[0], or 0. p[-1] to p[2] have to be there. */
static inline uint32_t frint_site(const volatile uint32_t *p) {
    const uint32_t w = p[0], before = p[-1], s = w & 31u, a = w >> 5 & 31u, n = before & 31u;
    if ((w & 0xfffffc00u) != 0x1e684000u || s == a || n == 31u) return 0u;
    if (before != (0x1e780000u | a << 5 | n) && before != (0x1e600000u | a << 5 | n)) return 0u;
    if (p[1] != (0x1e602000u | s << 16 | a << 5) || (p[2] & 0xff00001fu) != 0x54000001u) return 0u;
    return 0x1e620000u | n << 5 | s;
}

#endif /* MALUM_FRINT_SITE_H */
