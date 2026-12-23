/* SPDX-License-Identifier: MIT
 *
 * The hook of rosetta_nep_patch.py on a Cortex-A76 (qemu-aarch64 -cpu cortex-a76): calls the patched emitter, runs
 * the instructions it appends and compares all vector registers, NZCV and FPSR with the emulation in nep_emulate.h
 * and el0_translate.h. Marked instructions trap here as on the Pi and are emulated in the signal handler.
 *
 * Usage: test_rosetta_hook PATCHED_FILE EMITTER_OFFSET
 *
 * After Pectin's tests/cpu/rosetta_hook.c (372ef627), MIT, Copyright (c) 2026 pectin contributors.
 */
#define _GNU_SOURCE
#include <asm/sigcontext.h>
#include <fcntl.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <ucontext.h>

#include "el0_translate.h"

#define CHECK(x)                                                                                             \
    do {                                                                                                     \
        if (!(x)) {                                                                                          \
            printf("FAIL line %d: %s (word %08x, free %08x)\n", __LINE__, #x, current, code.free);           \
            exit(1);                                                                                         \
        }                                                                                                    \
    } while (0)

static struct code {
    uint32_t *data;
    uint64_t size, capacity;
    uint8_t other[492];
    uint32_t free;
} code;
static void (*emit)(struct code *, uint32_t);
static uint32_t *executable, current;

#define BOTH 0xff000000u
#define ONLY_V31 0x81000000u
#define ONLY_V30 0x41000000u
#define NONE 0x3f000000u
#define AXFLAG 0xd500405fu
#define LEAVE 0xd61f02a0u /* BR X21 */

struct state {
    uint64_t v[32][2], nzcv, fpsr, fpcr;
};
void execute(const uint32_t *entry, struct state *state);
__asm__(
    ".text\n.balign 4\n"
    ".macro all op, base\n"
    ".irp n, 0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31\n"
    "\\op q\\n, [\\base, #16*\\n]\n.endr\n.endm\n"
    ".globl execute\n"
    "execute:\n"
    "stp x29, x30, [sp, #-112]!\nstp d8, d9, [sp, #16]\nstp d10, d11, [sp, #32]\nstp d12, d13, [sp, #48]\n"
    "stp d14, d15, [sp, #64]\nstp x21, x22, [sp, #80]\nstr x23, [sp, #96]\n"
    "mov x22, x1\nmrs x23, fpcr\nldr x9, [x1, #512]\nldr x10, [x1, #520]\nldr x11, [x1, #528]\n"
    "all ldr, x1\n"
    "msr fpcr, x11\nmsr fpsr, x10\nmsr nzcv, x9\nadr x21, 1f\nbr x0\n"
    "1: mrs x9, nzcv\nmrs x10, fpsr\nmsr fpcr, x23\nstr x9, [x22, #512]\nstr x10, [x22, #520]\n"
    "all str, x22\n"
    "ldp d8, d9, [sp, #16]\nldp d10, d11, [sp, #32]\nldp d12, d13, [sp, #48]\nldp d14, d15, [sp, #64]\n"
    "ldp x21, x22, [sp, #80]\nldr x23, [sp, #96]\nldp x29, x30, [sp], #112\nret\n");

static uint64_t rng = 0x2545f4914f6cdd1dULL;
static uint32_t next(void) {
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return (uint32_t)(rng >> 16);
}

/* ---- what the instruction should do ---- */

static uint32_t mark(uint32_t w) {
    if ((w & 0xdf20fc00u) == 0x5e20e400u) return w >> 29 & 1u ? (w & ~(1u << 29)) | 1u << 11 : w | 1u << 23;
    return w | 1u << 31;
}

static int is_compare(uint32_t w) {
    return (w & 0xdf20fc00u) == 0x5e20e400u;
}
static int is_rounding(uint32_t w) {
    return (w & 0xffbe7c00u) == 0x1e284000u || (w & 0x9fbfec00u) == 0x0e21e800u;
}
static int is_packed(uint32_t w) {
    return (w & 0xbf20fc00u) == 0x0e20f400u;
}

static uint32_t shim(uint32_t w, uint64_t v[32][2], uint32_t fpcr) {
    static uint64_t memory[0x350 / 8];
    arm_saved_state64_t *ss = (arm_saved_state64_t *)memory;
    uint32_t *control = (uint32_t *)((uint8_t *)memory + CTX_FPCR_OFF);
    uint32_t *status = (uint32_t *)((uint8_t *)memory + CTX_FPSR_OFF);
    memset(memory, 0, sizeof memory);
    *(uint32_t *)((uint8_t *)memory + CTX_NEON_FLAVOR_OFF) = ARM_NEON_SAVED_STATE64;
    for (uint32_t i = 0; i < 32; ++i)
        write_qreg(ss, i, v[i]);
    *control = fpcr;
    CHECK(nep_emulate(ss, w) == SHIM_HANDLED);
    for (uint32_t i = 0; i < 32; ++i)
        read_qreg(ss, i, v[i]);
    return *status;
}

static uint32_t wanted(uint32_t w, uint64_t v[32][2], uint32_t fpcr) {
    const uint32_t d = w & 31, n = w >> 5 & 31, m = w >> 16 & 31;
    uint32_t flags = 0;
    if (is_rounding(w)) {
        uint64_t r[2] = {v[n][0], v[n][1]};
        CHECK(frint_regs(w, r, fpcr, &flags));
        memcpy(v[d], r, 16);
        return flags;
    }
    if (!is_packed(w) && !is_compare(w)) return shim(mark(w), v, fpcr);

    /* One lane at a time, in other registers. */
    uint64_t t[32][2] = {{0}}, r[2];
    if (is_compare(w)) {
        memcpy(t[1], v[n], 16), memcpy(t[2], v[m], 16);
        flags = shim(mark((w & 0xffe0fc00u) | 2u << 16 | 1u << 5 | 2u), t, fpcr);
        memcpy(v[d], t[2], 16);
        return flags;
    }
    const uint32_t wide = w >> 22 & 1, lanes = (w >> 30 & 1 ? 4 : 2) >> wide, bytes = wide ? 8 : 4;
    const uint32_t scalar = 0x9e200800u | wide << 22 | (w >> 23 & 1 ? 5u : 4u) << 12 | 2u << 16 | 1u << 5;
    r[0] = r[1] = 0;
    for (uint32_t i = 0; i < lanes; ++i) {
        memset(t, 0, sizeof t);
        memcpy(t[1], (uint8_t *)v[n] + i * bytes, bytes), memcpy(t[2], (uint8_t *)v[m] + i * bytes, bytes);
        flags |= shim(scalar, t, fpcr);
        memcpy((uint8_t *)r + i * bytes, t[0], bytes);
    }
    memcpy(v[d], r, 16);
    return flags;
}

static unsigned long traps;
static void undefined(int number, siginfo_t *info, void *context) {
    (void)number, (void)info;
    mcontext_t *mc = &((ucontext_t *)context)->uc_mcontext;
    struct fpsimd_context *fp = (struct fpsimd_context *)mc->__reserved;
    CHECK(fp->head.magic == FPSIMD_MAGIC);
    ++traps;
    const uint32_t w = *(uint32_t *)mc->pc;
    uint64_t v[32][2];
    memcpy(v, fp->vregs, sizeof v);
    fp->fpsr |= is_rounding(w) ? wanted(w, v, fp->fpcr) : shim(w, v, fp->fpcr);
    memcpy(fp->vregs, v, sizeof v);
    mc->pc += 4;
}

/* ---- inputs ---- */

static uint64_t number(int wide) {
    const uint32_t fb = wide ? 52 : 23, eb = wide ? 11 : 8;
    const uint64_t bias = (1ULL << (eb - 1)) - 1, bits = (uint64_t)next() << 32 | next();
    const uint64_t sign = bits >> 63 << (fb + eb);
    const uint64_t some = (next() & 1 ? bits : bits & ~0ULL << next() % fb) & ((1ULL << fb) - 1);
    switch (next() % 9) {
    case 0:
        return sign | (next() & 1 ? 0 : some); /* zero, subnormal */
    case 1:
        return next() & 1 ? sign | (2 * bias + 1) << fb | (next() & 1 ? 0 : some)
                          : sign | some; /* infinity, NaN */
    case 2:
        return sign | (uint64_t)(next() % (2 * bias + 1)) << fb | some;
    case 3:
        return sign | (bias + 30 + next() % 3) << fb | (next() & 1 ? 0 : some); /* near 2^31 */
    case 4:
        return sign | (bias + 62 + next() % 3) << fb | (next() & 1 ? 0 : some); /* near 2^63 */
    case 5:
        return sign | bias << fb;
    default:
        return sign | (bias - 3 + next() % 40) << fb | some;
    }
}

static struct state random_state(int wide) {
    struct state s;
    for (int i = 0; i < 32; ++i)
        for (int k = 0; k < 2; ++k)
            s.v[i][k] = wide ? number(1) : number(0) | number(0) << 32;
    if (next() % 4 == 0) memcpy(s.v[1], s.v[0], 16);
    s.nzcv = (uint64_t)(next() & 15) << 28;
    s.fpcr = (next() & 3) << 22;
    s.fpsr = 0;
    return s;
}

/* ---- the checks ---- */

static unsigned put(const uint32_t *before, unsigned count, uint32_t w, uint32_t free) {
    current = w;
    code.data = executable, code.size = 0, code.capacity = 4096, code.free = free;
    for (unsigned i = 0; i < count; ++i)
        emit(&code, before[i]);
    const uint64_t start = code.size;
    emit(&code, w);
    CHECK(code.free == free && code.data == executable);
    return (unsigned)(code.size - start) / 4;
}

static uint32_t last(const uint32_t *before, unsigned count, uint32_t w, uint32_t free) {
    CHECK(put(before, count, w, free) == 1);
    return executable[code.size / 4 - 1];
}

static void check_result(uint32_t w, uint32_t free, unsigned times) {
    const unsigned words = put(NULL, 0, w, free);
    executable[words] = LEAVE;
    __builtin___clear_cache((char *)executable, (char *)(executable + words + 1));
    for (unsigned i = 0; i < times; ++i) {
        const struct state in = random_state(w >> 22 & 1);
        struct state want = in, got = in;
        want.fpsr = wanted(w, want.v, (uint32_t)in.fpcr);
        execute(executable, &got);
        if (is_rounding(w) && want.fpsr & NEP_IOC)
            got.fpsr &= ~(uint64_t)NEP_IXC | want.fpsr; /* FRINTX adds it */
        for (uint32_t r = 30; r < 32; ++r)              /* free registers may change */
            if (free >> r & 1 && r != (w & 31)) memcpy(got.v[r], want.v[r], 16);
        if (memcmp(got.v, want.v, sizeof got.v) || got.nzcv != in.nzcv || got.fpsr != want.fpsr) {
            const uint32_t d = w & 31, n = w >> 5 & 31, m = w >> 16 & 31;
            printf("FAIL %08x free %08x: n %016lx %016lx m %016lx %016lx\n got %016lx %016lx flags %lx\n"
                   "want %016lx %016lx flags %lx\n",
                   w, free, in.v[n][1], in.v[n][0], in.v[m][1], in.v[m][0], got.v[d][1], got.v[d][0],
                   got.fpsr, want.v[d][1], want.v[d][0], want.fpsr);
            exit(1);
        }
    }
}

static unsigned forms;
static void all_masks(uint32_t w, unsigned times) {
    static const uint32_t masks[] = {BOTH, ONLY_V31, ONLY_V30, NONE};
    for (unsigned i = 0; i < 4; ++i)
        check_result(w, masks[i], times), ++forms;
}

static void check_results(void) {
    for (uint32_t wide = 0; wide < 2; ++wide) {
        const uint32_t size = wide << 22;
        for (uint32_t opcode = 0; opcode < 6; ++opcode) {
            const uint32_t w = 0x1e200800 | size | opcode << 12;
            all_masks(w | 1 << 16, 4000);     /* v0 = v0 op v1 */
            all_masks(w | 1 << 5, 2000);      /* v0 = v1 op v0 */
            all_masks(w | 2 | 1 << 16, 2000); /* v2 = v0 op v1 */
            all_masks(w | 24 | 24 << 5 | 15 << 16, 2000);
            all_masks(w | 3 | 3 << 5 | 3 << 16, 1000);
            CHECK(put(NULL, 0, w | 1 << 16, BOTH) == (opcode < 4 ? 6 : 3));
            CHECK(last(NULL, 0, w | 1 << 16, ONLY_V31) == (w | 1 << 16 | 1u << 31));
        }
        for (uint32_t opcode = 3; opcode < 16; ++opcode) {
            if (!(0xdf38 >> opcode & 1) || opcode == 4 + wide) continue;
            all_masks(0x1e204000 | size | opcode << 15 | 7 << 5 | 7, 4000);
        }
        const uint32_t compares[] = {0x5e20e400, 0x7e20e400, 0x7ea0e400};
        for (unsigned i = 0; i < 3; ++i) {
            const uint32_t w = compares[i] | size;
            all_masks(w | 1 << 5, 4000); /* v0 = v1 op v0 */
            all_masks(w | 3 | 1 << 5 | 2 << 16, 4000);
            all_masks(w, 1000);
            check_result(w | 1 | 1 << 5, BOTH, 4000); /* v1 = v1 op v0: needs v31 */
            check_result(w | 1 | 1 << 5, ONLY_V31, 4000);
            CHECK(last(NULL, 0, w | 1 | 1 << 5, NONE) == (w | 1 | 1 << 5));
            CHECK(last(NULL, 0, w | 24 | 24 << 16, BOTH) == (w | 24 | 24 << 16));
        }
        for (uint32_t minimum = 0; minimum < 2; ++minimum) {
            for (uint32_t q = wide; q < 2; ++q) {
                const uint32_t w = 0x0e20f400 | size | minimum << 23 | q << 30;
                all_masks(w | 3 | 1 << 16, 4000);
                all_masks(w | 26 | 25 << 5 | 24 << 16, 2000);
                for (unsigned i = 0; i < 2; ++i) {
                    const uint32_t free = i ? ONLY_V31 : BOTH;
                    check_result(w | 1 << 16, free, 4000);
                    check_result(w | 1 << 5, free, 4000);
                    check_result(w | 5 | 5 << 5 | 5 << 16, free, 1000);
                }
                CHECK(last(NULL, 0, w | 1 << 16, NONE) == (w | 1 << 16)); /* Arm's rules for NaN and zeros */
            }
        }
        for (uint32_t exact = 0; exact < 2; ++exact) {
            for (uint32_t far = 0; far < 2; ++far) {
                for (uint32_t same = 0; same < 2; ++same) {
                    const uint32_t regs = same ? 24 | 24 << 5 : 24 | 1 << 5;
                    all_masks(0x1e284000 | size | exact << 15 | far << 16 | regs, 4000);
                    if (!wide && far) continue;
                    const uint32_t vector = 0x0e21e800 | size | exact << 29 | far << 12 | regs;
                    all_masks(vector | 1u << 30, 4000);
                    if (!wide) all_masks(vector, 4000);
                }
            }
        }
    }
    printf("results: ok, %u forms, %lu traps\n", forms, traps);
    CHECK(traps);
}

static void check_flags(void) {
    const uint32_t compares[] = {0x1e212000, 0x1e612010}; /* FCMP S0, S1 and FCMPE D0, D1 */
    for (int i = 0; i < 2; ++i) {
        for (int k = 0; k < 20000; ++k) {
            const struct state in = random_state(i);
            struct state plain = in, got = in;
            for (int with = 0; with < 2; ++with) {
                CHECK(put(compares + i, 1, with ? AXFLAG : 0xd503201fu, BOTH) == (with ? 3 : 1));
                executable[code.size / 4] = LEAVE;
                __builtin___clear_cache((char *)executable, (char *)(executable + 8));
                execute(executable, with ? &got : &plain);
            }
            /* AXFLAG: N = 0, Z = Z | V, C = C & ~V, V = 0; V stays here. */
            const uint32_t f = (uint32_t)(plain.nzcv >> 28), v = f & 1;
            CHECK(got.nzcv >> 28 == ((((f >> 2 & 1) | v) << 2) | ((f >> 1 & ~v & 1) << 1) | v));
            CHECK(got.fpsr == plain.fpsr && !memcmp(got.v, in.v, sizeof in.v));
        }
    }
    CHECK(last((uint32_t[]){0xd503201fu}, 1, AXFLAG, BOTH) == AXFLAG);
    puts("flags: ok");
}

static void check_words(void) {
    const uint32_t mrs = 0xd53b4218, parity = 0x531a6b18, read_v = 0x531c7318, mov = 0xaa0003f8,
                   nop = 0xd503201f;
    CHECK(last((uint32_t[]){mrs}, 1, parity, BOTH) == read_v);
    CHECK(last((uint32_t[]){mrs, nop, nop, nop}, 4, parity, BOTH) == read_v);
    CHECK(last((uint32_t[]){mrs, nop, nop, nop, nop}, 5, parity, BOTH) == parity);
    CHECK(last((uint32_t[]){mrs, mov}, 2, parity, BOTH) == parity);
    CHECK(last((uint32_t[]){mrs + 1}, 1, parity, BOTH) == parity);
    CHECK(last(NULL, 0, parity, BOTH) == parity);
    CHECK(last((uint32_t[]){mrs}, 1, 0x935a6b18, BOTH) == 0x935c7318); /* SBFX X24, X24, #26, #1 */
    CHECK(last((uint32_t[]){mrs}, 1, 0x531b6f18, BOTH) == 0x531b6f18); /* bit 27 */
    /* The estimates, and their neighbours. */
    CHECK(last(NULL, 0, 0x4ea1d801, BOTH) == 0x0ee1d801 && last(NULL, 0, 0x6ea1d801, NONE) == 0x2ee1d801);
    CHECK(last(NULL, 0, 0x5ea1d818, BOTH) == 0x5ea1e818 && last(NULL, 0, 0x7ea1d818, NONE) == 0x7ea1e818);
    CHECK(last(NULL, 0, 0x4ee1d801, BOTH) == 0x4ee1d801 && last(NULL, 0, 0x0ea1d801, BOTH) == 0x0ea1d801);
    /* Every other word stays as it is. */
    unsigned long same = 0;
    for (unsigned i = 0; i < 3000000; ++i) {
        const uint32_t w = i & 1 ? next() : (next() & 0x61ffffff) | 0x1e000000;
        const uint32_t d = w & 31, n = w >> 5 & 31;
        if ((w & 0xffa00c00) == 0x1e200800 && (w >> 12 & 15) < 6) continue;
        if ((w & 0xffa07c00) == 0x1e204000 && d == n && d < 16) continue;
        if (is_compare(w) && d < 16) continue;
        if (is_packed(w) || is_rounding(w) || (w & 0xdffffc00) == 0x4ea1d800 ||
            (w & 0xdffffc00) == 0x5ea1d800)
            continue;
        if ((w & 0x3fbffc00) == 0x131a6800) continue;
        CHECK(last(NULL, 0, w, BOTH) == w);
        ++same;
    }
    printf("words: ok, %lu unchanged\n", same);
}

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    const int fd = open(argv[1], O_RDONLY);
    struct stat st;
    if (fd < 0 || fstat(fd, &st)) return 2;
    uint8_t *file = mmap(NULL, (size_t)st.st_size, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE, fd, 0);
    executable = mmap(NULL, 65536, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    if (file == MAP_FAILED || executable == MAP_FAILED) return 2;
    emit = (void (*)(struct code *, uint32_t))(file + strtoul(argv[2], NULL, 0));
    struct sigaction sa = {.sa_sigaction = undefined, .sa_flags = SA_SIGINFO};
    sigaction(SIGILL, &sa, NULL);
    check_words();
    check_flags();
    check_results();
    puts("PASS");
    return 0;
}
