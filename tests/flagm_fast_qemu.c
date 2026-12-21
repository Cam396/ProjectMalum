/* SPDX-License-Identifier: MIT
 *
 * Driver for the bare-metal flagm_fast.S test (tests/flagm_fast_qemu.S has the vectors and the EL0 entry).
 *
 * Each case runs one instruction at EL0, followed by SVC #0, with random x0..x30 and NZCV, and checks:
 *   - NZCV afterwards equals malum-xlate/flagm_emulate.h's result (the C shim's emulation, itself checked
 *     against the Arm pseudocode by tests/test_flagm_emulate.c), and the PC moved past the instruction
 *   - every register is unchanged when the SVC arrives (the fast path restores what it spills, and the
 *     path it sends on to XNU sees the registers as the exception left them)
 *   - which path took the trap: the fast path when the ABI word, the thread and the kept table say so, the
 *     XNU stand-in (which emulates with flagm_emulate.h) otherwise
 *
 * Prints "flagm_fast: <n> cases ok" and PASS on the PL011 UART, then powers off through PSCI. */
#include <stdint.h>

typedef struct {
    uint32_t flavor;
    uint32_t count;
    uint64_t x[29];
    uint64_t fp;
    uint64_t lr;
    uint64_t sp;
    uint64_t pc;
    uint32_t cpsr;
    uint32_t aspsr;
    uint64_t far;
    uint32_t esr;
    uint32_t exception;
} __attribute__((packed)) arm_saved_state64_t;
#include "flagm_emulate.h"

struct hframe {
    uint64_t x[31];
    uint64_t elr, spsr, esr;
    uint64_t pad[2];
};
_Static_assert(sizeof(struct hframe) == 288, "frame layout");

void harness_run(const struct hframe *f);

/* What flagm_fast.S reads in place of XNU's data. */
struct abi {
    uint64_t magic, record, flags;
    uint64_t *kept;
};
struct abi flagm_trap_abi;
uint64_t flagm_ptov_table[8 * 3];
uint64_t flagm_real_phys_size, flagm_gphys_base, flagm_gvirt_base;
static uint64_t kept_table[16384];
static uint64_t fake_thread[0x300 / 8];

#define MAGIC 0x32534e4350415254ull
#define FLAG_FAST 2ull
#define FLAG_NOP 4ull

static volatile uint32_t user_code[64] __attribute__((aligned(4096)));

/* The compiler may call these for struct copies. */
void *memcpy(void *d, const void *s, unsigned long n) {
    unsigned char *dp = d;
    const unsigned char *sp = s;
    while (n--)
        *dp++ = *sp++;
    return d;
}
void *memset(void *d, int c, unsigned long n) {
    unsigned char *dp = d;
    while (n--)
        *dp++ = (unsigned char)c;
    return d;
}

/* ---- UART ---- */
static void putc_(char c) {
    *(volatile uint32_t *)0x09000000ul = (uint32_t)c;
}
static void puts_(const char *s) {
    while (*s)
        putc_(*s++);
}
static void puthex(uint64_t v) {
    puts_("0x");
    for (int i = 60; i >= 0; i -= 4)
        putc_("0123456789abcdef"[(v >> i) & 15]);
}
static void putdec(uint64_t v) {
    char b[24];
    int n = 0;
    do {
        b[n++] = (char)('0' + v % 10);
        v /= 10;
    } while (v);
    while (n)
        putc_(b[--n]);
}

void harness_bad(uint64_t esr, uint64_t elr) {
    puts_("FAIL: unexpected exception esr=");
    puthex(esr);
    puts_(" elr=");
    puthex(elr);
    puts_("\n");
    for (;;)
        __asm__ volatile("wfi");
}

/* ---- the XNU stand-in ---- */
static uint32_t slow_ec0;    /* EC 0 traps that reached it */
static struct hframe result; /* the state at the SVC */

/* 0: resume EL0 from f; 1: return from harness_run. */
int harness_slow(struct hframe *f) {
    const uint32_t ec = (uint32_t)(f->esr >> 26) & 0x3fu;
    if (ec == 0x15u) {
        result = *f;
        return 1;
    }
    if (ec != 0u) harness_bad(f->esr, f->elr);
    ++slow_ec0;
    const uint32_t w = *(volatile uint32_t *)f->elr;
    arm_saved_state64_t ss;
    for (int i = 0; i < 29; ++i)
        ss.x[i] = f->x[i];
    ss.fp = f->x[29];
    ss.lr = f->x[30];
    ss.pc = f->elr;
    ss.cpsr = (uint32_t)f->spsr;
    if (!flagm_emulate(&ss, w)) ss.pc += 4; /* any other undefined instruction: skip it */
    f->elr = ss.pc;
    f->spsr = (f->spsr & ~0xf0000000ull) | (ss.cpsr & 0xf0000000u);
    return 0;
}

/* ---- cases ---- */
static uint64_t rng = 0x2545f4914f6cdd1dull;
static uint64_t rnd(void) {
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return rng;
}

static uint32_t cases, failures;

static void fail(const char *what, uint32_t insn, uint64_t got, uint64_t want) {
    if (failures++ < 20) {
        puts_("FAIL ");
        puts_(what);
        puts_(" case=");
        putdec(cases);
        puts_(" insn=");
        puthex(insn);
        puts_(" got=");
        puthex(got);
        puts_(" want=");
        puthex(want);
        puts_("\n");
    }
}

/* Run insn at EL0 once. want_fast: 1 = must not reach the XNU stand-in, 0 = must, -1 = either. */
static void run_case(uint32_t insn, uint64_t spsr_extra, int want_fast) {
    user_code[0] = insn;
    user_code[1] = 0xd4000001u; /* svc #0 */
    __asm__ volatile("dsb sy\nic iallu\ndsb sy\nisb" ::: "memory");
    struct hframe in;
    for (int i = 0; i < 31; ++i) {
        const uint64_t k = rnd() & 3;
        in.x[i] = k == 0 ? 0 : k == 1 ? (rnd() & 0x1ffff) : rnd();
    }
    in.elr = (uint64_t)(uintptr_t)user_code;
    in.spsr = ((rnd() & 0xf) << 28) | spsr_extra; /* EL0t */
    in.esr = 0;

    arm_saved_state64_t ss;
    for (int i = 0; i < 29; ++i)
        ss.x[i] = in.x[i];
    ss.fp = in.x[29];
    ss.lr = in.x[30];
    ss.pc = in.elr;
    ss.cpsr = (uint32_t)in.spsr;
    const int is_flagm = flagm_emulate(&ss, insn);
    const uint64_t want_nzcv = is_flagm ? (ss.cpsr & 0xf0000000u) : (in.spsr & 0xf0000000ull);

    slow_ec0 = 0;
    harness_run(&in);
    ++cases;
    for (int i = 0; i < 31; ++i)
        if (result.x[i] != in.x[i])
            fail("register", insn, (uint64_t)i << 56 | (result.x[i] & 0xffffffffffffffull), in.x[i]);
    if ((result.spsr & 0xf0000000ull) != want_nzcv) fail("nzcv", insn, result.spsr, want_nzcv);
    if (result.elr != in.elr + 8) fail("pc", insn, result.elr, in.elr + 8);
    if (want_fast == 1 && slow_ec0 != 0) fail("took the slow path", insn, slow_ec0, 0);
    if (want_fast == 0 && slow_ec0 != 1) fail("took the fast path", insn, slow_ec0, 1);
}

static uint32_t random_flagm(void) {
    const uint32_t rn = (uint32_t)(rnd() & 31);
    switch (rnd() % 6) {
    case 0:
        return 0xd500401fu;
    case 1:
        return 0xd500405fu;
    case 2:
        return 0xd500403fu;
    case 3:
        return 0x3a00080du | (rn << 5);
    case 4:
        return 0x3a00480du | (rn << 5);
    default:
        return 0xba000400u | ((uint32_t)(rnd() & 63) << 15) | (rn << 5) | (uint32_t)(rnd() & 15);
    }
}

static uint32_t kept_slot(uint64_t pa) {
    return (uint32_t)((pa >> 2) ^ (pa >> 16)) & 16383u;
}

static void every_encoding(int want_fast) {
    run_case(0xd500401fu, 0, want_fast);
    run_case(0xd500405fu, 0, want_fast);
    run_case(0xd500403fu, 0, want_fast);
    for (uint32_t rn = 0; rn < 32; ++rn)
        for (int k = 0; k < 4; ++k) {
            run_case(0x3a00080du | (rn << 5), 0, want_fast);
            run_case(0x3a00480du | (rn << 5), 0, want_fast);
            run_case(0xba000400u | ((uint32_t)(rnd() & 63) << 15) | (rn << 5) | (uint32_t)(rnd() & 15), 0,
                     want_fast);
        }
    for (int k = 0; k < 400; ++k)
        run_case(random_flagm(), 0, want_fast);
}

void harness_main(void) {
    puts_("flagm_fast: start\n");
    flagm_ptov_table[0] = 0x40000000ull; /* pa */
    flagm_ptov_table[1] = 0x40000000ull; /* va: with the MMU off the direct map is the identity */
    flagm_ptov_table[2] = 0x40000000ull; /* len */
    __asm__ volatile("msr tpidr_el1, %0" ::"r"(fake_thread));

    /* No kext ABI: everything goes to XNU. */
    every_encoding(0);
    /* The ABI, fast path on: everything is handled in the vector. */
    flagm_trap_abi.magic = MAGIC;
    flagm_trap_abi.flags = FLAG_FAST;
    every_encoding(1);
    /* Not FlagM (UDF #0, an SVE word): to XNU, registers untouched. */
    run_case(0x00000000u, 0, 0);
    run_case(0x04000000u, 0, 0);
    /* Gates. */
    flagm_trap_abi.flags = 0;
    run_case(0xd500401fu, 0, 0);
    flagm_trap_abi.flags = FLAG_FAST | 1u;
    run_case(0xd500401fu, 0, 1);
    flagm_trap_abi.record = 0x1234;
    run_case(0xd500401fu, 0, 0); /* census on */
    flagm_trap_abi.record = 0;
    flagm_trap_abi.magic = MAGIC ^ 1;
    run_case(0xd500401fu, 0, 0);
    flagm_trap_abi.magic = MAGIC;
    /* SPSR.SS cannot be set here: ERET clears PSTATE.SS unless MDSCR_EL1.SS is on. */
    fake_thread[0x120 / 8] = 1; /* translated, not yet bound */
    run_case(0xd500401fu, 0, 0);
    fake_thread[0x270 / 8] = 0xfffffe0012345678ull; /* bound */
    run_case(0xd500401fu, 0, 1);
    fake_thread[0x120 / 8] = 0;
    fake_thread[0x270 / 8] = 0;
    /* Site rewriting on: only sites in the kept table are emulated here. */
    flagm_trap_abi.kept = kept_table;
    flagm_trap_abi.flags = FLAG_FAST | FLAG_NOP;
    const uint64_t pa = (uint64_t)(uintptr_t)user_code;
    run_case(0xd500401fu, 0, 0);
    kept_table[kept_slot(pa)] = pa; /* without the tag bit: not a hit */
    run_case(0xd500401fu, 0, 0);
    kept_table[kept_slot(pa)] = pa | 1u;
    every_encoding(1);
    kept_table[kept_slot(pa) ^ 1] = pa | 1u; /* the wrong slot */
    kept_table[kept_slot(pa)] = 0;
    run_case(0xd500401fu, 0, 0);
    flagm_trap_abi.kept = 0; /* NOP flag without a table: the fast path handles everything */
    run_case(0xd500401fu, 0, 1);
    /* An address the direct map does not cover: to XNU. */
    flagm_ptov_table[2] = 0x1000;
    run_case(0xd500401fu, 0, 0);
    flagm_ptov_table[2] = 0;
    flagm_gphys_base = 0x40000000ull;
    flagm_gvirt_base = 0x40000000ull;
    flagm_real_phys_size = 0x40000000ull; /* the gPhysBase/gVirtBase fallback */
    run_case(0xd500401fu, 0, 1);
    flagm_gvirt_base = 0;
    run_case(0xd500401fu, 0, 0);

    putdec(cases);
    puts_(" cases, ");
    putdec(failures);
    puts_(" failures\n");
    puts_(failures ? "FAIL\n" : "flagm_fast: PASS\n");
}
