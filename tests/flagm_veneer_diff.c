/* SPDX-License-Identifier: MIT
 *
 * malum-xlate/flagm_veneer.h against the processor's own CFINV and RMIF, on one that has FEAT_FlagM (qemu-aarch64 -cpu max):
 * every flag before, every mask, with every shift for some source registers and every register for some shifts. All registers, SP and the red zone have to stay. */
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>

#include "flagm_veneer.h"

struct state {
    uint64_t x[31], sp, nzcv; /* x29 and x30 are the harness's own */
};

/* Call code (ends with RET X30) with *s in the registers and SP = s->sp, and store what it leaves. */
void run(void (*code)(void), struct state *s);
__asm__(
    ".text\n.globl run\nrun:\n"
    "stp x29, x30, [sp, #-112]!\nstp x19, x20, [sp, #16]\nstp x21, x22, [sp, #32]\nstp x23, x24, [sp, #48]\n"
    "stp x25, x26, [sp, #64]\nstp x27, x28, [sp, #80]\nstr x1, [sp, #96]\n"
    "adrp x9, saved\nadd x9, x9, :lo12:saved\nmov x10, sp\nstr x10, [x9]\nstr x0, [x9, #8]\n"
    "ldr x9, [x1, #256]\nmsr nzcv, x9\nldr x9, [x1, #248]\nmov sp, x9\nmov x30, x1\n"
    "ldp x0, x1, [x30]\nldp x2, x3, [x30, #16]\nldp x4, x5, [x30, #32]\nldp x6, x7, [x30, #48]\n"
    "ldp x8, x9, [x30, #64]\nldp x10, x11, [x30, #80]\nldp x12, x13, [x30, #96]\nldp x14, x15, [x30, #112]\n"
    "ldp x16, x17, [x30, #128]\nldp x18, x19, [x30, #144]\nldp x20, x21, [x30, #160]\nldp x22, x23, [x30, "
    "#176]\n"
    "ldp x24, x25, [x30, #192]\nldp x26, x27, [x30, #208]\nldr x28, [x30, #224]\n"
    "adrp x29, saved\nadd x29, x29, :lo12:saved\nldr x29, [x29, #8]\nblr x29\n"
    "adrp x29, saved\nadd x29, x29, :lo12:saved\nldr x29, [x29]\nldr x30, [x29, #96]\n"
    "stp x0, x1, [x30]\nstp x2, x3, [x30, #16]\nstp x4, x5, [x30, #32]\nstp x6, x7, [x30, #48]\n"
    "stp x8, x9, [x30, #64]\nstp x10, x11, [x30, #80]\nstp x12, x13, [x30, #96]\nstp x14, x15, [x30, #112]\n"
    "stp x16, x17, [x30, #128]\nstp x18, x19, [x30, #144]\nstp x20, x21, [x30, #160]\nstp x22, x23, [x30, "
    "#176]\n"
    "stp x24, x25, [x30, #192]\nstp x26, x27, [x30, #208]\nstr x28, [x30, #224]\n"
    "mrs x9, nzcv\nstr x9, [x30, #256]\nmov x9, sp\nstr x9, [x30, #248]\nmov sp, x29\n"
    "ldp x19, x20, [sp, #16]\nldp x21, x22, [sp, #32]\nldp x23, x24, [sp, #48]\nldp x25, x26, [sp, #64]\n"
    "ldp x27, x28, [sp, #80]\nldp x29, x30, [sp], #112\nret\n"
    ".pushsection .data\n.balign 8\nsaved: .quad 0, 0\n.popsection\n");

static uint64_t stack[256] __attribute__((aligned(16)));
static unsigned long cases;

static int same(uint32_t *page, uint32_t w, uint64_t seed) {
    uint32_t *own = page, *site = page + 16, *veneer = page + 2048;
    const uint32_t n = flagm_veneer(veneer, w, (uint64_t)site, (uint64_t)veneer);
    if (n == 0u) return -1;
    own[0] = w;
    site[0] = fv_branch((uint64_t)site, (uint64_t)veneer);
    own[1] = site[1] = 0xd65f03c0u; /* ret */
    __builtin___clear_cache((char *)page, (char *)(page + 4096));
    for (unsigned flags = 0; flags < 16u; ++flags) {
        struct state before = {{0}, 0, 0}, wanted, got;
        for (unsigned i = 0; i < 29u; ++i) {
            seed = seed * 6364136223846793005ull + 1442695040888963407ull;
            before.x[i] = seed ^ seed >> 29;
        }
        before.nzcv = (uint64_t)flags << 28;
        before.sp = (uint64_t)&stack[128];
        for (unsigned i = 0; i < 256u; ++i)
            stack[i] = i * 0x0101010101010101ull;
        wanted = got = before;
        run((void (*)(void))(uintptr_t)own, &wanted);
        run((void (*)(void))(uintptr_t)site, &got);
        ++cases;
        if (memcmp(&wanted, &got, sizeof(got)) != 0) {
            printf("FAIL %08x flags %x: nzcv %llx, wanted %llx\n", w, flags, (unsigned long long)got.nzcv,
                   (unsigned long long)wanted.nzcv);
            return 0;
        }
        for (unsigned i = 112u; i < 256u; ++i) /* the red zone and what is above */
            if (stack[i] != i * 0x0101010101010101ull) return printf("FAIL %08x: the stack\n", w), 0;
    }
    return 1;
}

int main(void) {
    uint32_t *page = mmap(0, 16384, PROT_READ | PROT_WRITE | PROT_EXEC, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    unsigned refused = 0, bad = 0;
    if (page == MAP_FAILED) return 2;
    bad += same(page, 0xd500401fu, 1) != 1;
    for (uint32_t mask = 0; mask < 16u; ++mask)
        for (uint32_t shift = 0; shift < 64u; ++shift)
            for (uint32_t xn = 0; xn < 32u; ++xn) {
                if (xn == 29u || xn == 30u || (shift % 13u != 0u && xn % 15u > 2u)) continue;
                const int ok =
                    same(page, 0xba000400u | shift << 15 | xn << 5 | mask, mask * 64u + shift + xn);
                refused += ok < 0;
                bad += ok == 0;
                if (ok < 0 && shift == 0u && (mask == 9u || mask == 15u)) return printf("FAIL refused\n"), 1;
            }
    uint32_t out[FV_WORDS];
    const uint64_t at = 0x3ffc00000000ull;
    bad += flagm_veneer(out, 0xd503201fu, at, at + 64) != 0u;       /* a NOP */
    bad += flagm_veneer(out, 0xd500401fu, at, at + FV_REACH) != 0u; /* back is one word too far */
    bad += flagm_veneer(out, 0xd500401fu, at, at + FV_REACH - 64) == 0u;
    bad += fv_branch(at, at + FV_REACH) != 0u || fv_branch(at, at + 2) != 0u; /* and there */
    bad += fv_branch(at, at + 8) != 0x14000002u || fv_branch(at, at - 4) != 0x17ffffffu;
    printf("%lu cases, %u refused, %u bad\n", cases, refused, bad);
    if (!bad) puts("PASS");
    return bad != 0;
}
