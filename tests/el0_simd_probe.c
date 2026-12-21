// SPDX-License-Identifier: MIT
// el0_simd_probe N: runs case N (dies with SIGILL if nothing emulates it) of the instructions the EL1 shim emulates on the Cortex-A76 and Neoverse N1, prints V3 (or W8 and NZCV) and FPSR.
// test_el1_simd.py's models check the output; see that file's probe_cases().
#include <stdint.h>

int printf(const char *, ...);
#define RUN(word)                                                                                            \
    __asm__ volatile(                                                                                        \
        "ldr q0, [%[in]]\n ldr q1, [%[in], #16]\n ldr q2, [%[in], #32]\n msr fpsr, xzr\n"                    \
        "msr fpcr, %[fpcr]\n movi v3.16b, #0xa5\n mov x8, #0x5a5a\n msr nzcv, xzr\n .inst " #word "\n"       \
        "str q3, [%[out]]\n mrs %[fpsr], fpsr\n mrs %[nzcv], nzcv\n mov %[w8], x8\n msr fpcr, xzr\n"         \
        : [fpsr] "=&r"(fpsr), [nzcv] "=&r"(nzcv), [w8] "=&r"(w8)                                             \
        : [in] "r"(in), [out] "r"(out), [fpcr] "r"(fpcr)                                                     \
        : "v0", "v1", "v2", "v3", "x8", "memory", "cc")

int main(int argc, char **argv) {
    if (argc != 2) return 2;
    int n = 0;
    for (const char *p = argv[1]; *p; p++)
        n = n * 10 + (*p - '0');
    // V0, V1, V2 as (lo, hi) pairs
    static const uint64_t ins[][6] = {
        {0x0123456789abcdefULL, 0xfedcba9876543210ULL, 0x0f0f0f0f0f0f0f0fULL, 0xf00ff00ff00ff00fULL,
         0x3333333333333333ULL, 0xaaaaaaaaaaaaaaaaULL},
        {0x41e0000000100000ULL, 0, 0, 0, 0, 0}, // 2^31 + 0.5 (double)
        {0xc1e0000000100000ULL, 0, 0, 0, 0, 0}, // -2^31 - 0.5
        {0xbfd3333333333333ULL, 0, 0, 0, 0, 0}, // -0.3
        {0x4004000000000000ULL, 0, 0, 0, 0, 0}, // 2.5
        {0x40200000bf000000ULL, 0x5f000000cf000001ULL, 0, 0, 0,
         0}, // floats: -0.5, 2.5, -2^31*(1+2^-23), 2^63
        {0xc3e0000000000000ULL, 0x43e0000000000000ULL, 0, 0, 0, 0}, // doubles: -2^63, 2^63
        {0x7ff8000000000000ULL, 0, 0, 0, 0, 0},                     // NaN
    };
    uint64_t out[2] = {0, 0}, fpsr = 0, nzcv = 0, w8 = 0, fpcr = 0;
    const uint64_t *in;
    switch (n) {
    case 0:
        in = ins[0];
        RUN(0xce010803);
        break; // EOR3 V3.16B, V0.16B, V1.16B, V2.16B
    case 1:
        in = ins[0];
        RUN(0xce210803);
        break; // BCAX V3.16B, V0.16B, V1.16B, V2.16B
    case 2:
        in = ins[0];
        RUN(0xce618c03);
        break; // RAX1 V3.2D, V0.2D, V1.2D
    case 3:
        in = ins[0];
        RUN(0xce813403);
        break; // XAR V3.2D, V0.2D, V1.2D, #13
    case 4:
        in = ins[1];
        RUN(0x1e684003);
        break; // FRINT32Z D3, D0
    case 5:
        in = ins[2];
        RUN(0x1e684003);
        break; // FRINT32Z D3, D0
    case 6:
        in = ins[3];
        RUN(0x1e68c003);
        break; // FRINT32X D3, D0 (nearest)
    case 7:
        in = ins[4];
        RUN(0x1e69c003);
        break; // FRINT64X D3, D0 (nearest)
    case 8:
        in = ins[5];
        fpcr = 1u << 22;
        RUN(0x6e21e803);
        break; // FRINT32X V3.4S, V0.4S (toward +inf)
    case 9:
        in = ins[6];
        RUN(0x4e61f803);
        break; // FRINT64Z V3.2D, V0.2D
    case 10:
        in = ins[7];
        RUN(0x1e294003);
        break; // FRINT64Z S3, S0 (on the NaN's low word: 0)
    case 11:
        in = ins[1];
        RUN(0x1e7e0008);
        break; // FJCVTZS W8, D0
    case 12:
        in = ins[2];
        RUN(0x1e7e0008);
        break; // FJCVTZS W8, D0
    case 13:
        in = ins[4];
        RUN(0x1e7e0008);
        break; // FJCVTZS W8, D0
    case 14:
        in = ins[7];
        RUN(0x1e7e0008);
        break; // FJCVTZS W8, D0
    default:
        return 2;
    }
    printf("%d %016llx %016llx fpsr=%llx nzcv=%llx w8=%llx\n", n, (unsigned long long)out[0],
           (unsigned long long)out[1], (unsigned long long)fpsr, (unsigned long long)(nzcv >> 28),
           (unsigned long long)(w8 & 0xffffffffu));
    return 0;
}
