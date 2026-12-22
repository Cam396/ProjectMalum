// SPDX-License-Identifier: MIT
/* Runs the kernel's own flush_mmu_tlb_region_asid_async, taken from a local kernelcache by test_tlb_pages.py,
 * under qemu-aarch64 and checks which addresses it flushes. Each TLBI was replaced by a store of its operand:
 * last-level flushes (VALE1IS, VAALE1IS) to the log in x15, all others to the log in x17.
 *
 * usage: tlb_pages_qemu <routine> <patched: 0 or 1> */

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

enum { kLog = 4096, kLimit = 256 };
static uint64_t g_last[kLog], g_any[kLog];
static unsigned g_last_n, g_any_n;
static void *g_code;

static void flush(uint64_t va, uint64_t bytes, void *pmap, uint32_t last_level) {
    register uint64_t x0 __asm__("x0") = va;
    register uint64_t x1 __asm__("x1") = bytes;
    register void *x2 __asm__("x2") = pmap;
    register uint64_t x3 __asm__("x3") = last_level;
    register uint64_t *x15 __asm__("x15") = g_last;
    register uint64_t *x17 __asm__("x17") = g_any;
    register void *x19 __asm__("x19") = g_code;
    __asm__ volatile("blr x19"
                     : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x15), "+r"(x17)
                     : "r"(x19)
                     : "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x16", "x30",
                       "cc", "memory");
    g_last_n = (unsigned)(x15 - g_last);
    g_any_n = (unsigned)(x17 - g_any);
}

/* Returns 0 if exactly what it must flush was flushed. */
static int check(unsigned shift, unsigned pages, unsigned asid, unsigned type, unsigned last, int patched) {
    const uint64_t field = (1ULL << 44) - 1u;
    static uint8_t pmap[256], attr[128], levels[256];
    memset(pmap, 0, sizeof(pmap));
    *(void **)(pmap + 32) = attr;
    *(void **)attr = levels;
    *(uint32_t *)(attr + 72) = 3u; /* the leaf level's index */
    *(uint64_t *)(levels + 16 + 3 * 56) = shift;
    *(uint16_t *)(pmap + 148) = (uint16_t)asid;
    pmap[170] = (uint8_t)type;

    const uint64_t va = 0x16f3a4000ULL; /* 16 KiB aligned */
    flush(va, (uint64_t)pages << shift, pmap, last);
    if (pages > 1u && (!patched || pages > kLimit)) {
        /* One flush of everything (0), or of this address space. */
        const int by_asid = patched && asid != 0u && type != 3u;
        return !(g_last_n == 0u && g_any_n == 1u && g_any[0] == (by_asid ? (uint64_t)asid << 48 : 0u));
    }
    const uint64_t *log = last ? g_last : g_any;
    if ((last ? g_last_n : g_any_n) != pages || (last ? g_any_n : g_last_n) != 0u) return 1;
    for (unsigned i = 0; i < pages; ++i) {
        if ((log[i] & field) != ((va + ((uint64_t)i << shift)) >> 12 & field)) return 1;
        if (type != 3u && log[i] >> 48 != asid) return 1;
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 3) return 2;
    const int patched = atoi(argv[2]);
    FILE *f = fopen(argv[1], "rb");
    g_code = mmap(NULL, 65536, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (!f || g_code == MAP_FAILED) return 2;
    const size_t n = fread(g_code, 1, 65536, f);
    fclose(f);
    if (n == 0u || mprotect(g_code, 65536, PROT_READ | PROT_EXEC)) return 2;
    __builtin___clear_cache((char *)g_code, (char *)g_code + n);

    unsigned bad = 0, total = 0;
    for (unsigned shift = 12; shift <= 14; shift += 2)
        for (unsigned pages = 1; pages <= 600; ++pages)
            for (unsigned asid = 0; asid <= 77; asid += 77)
                for (unsigned type = 0; type <= 3; type += 3)
                    for (unsigned last = 0; last <= 1; ++last, ++total)
                        if (check(shift, pages, asid, type, last, patched) && bad++ < 8)
                            fprintf(stderr,
                                    "FAIL shift %u pages %u asid %u type %u last %u: %u + %u flushes\n",
                                    shift, pages, asid, type, last, g_last_n, g_any_n);
    printf("tlb_pages_qemu: %u of %u cases wrong (patched=%d)\n", bad, total, patched);
    return bad != 0u;
}
