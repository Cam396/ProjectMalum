/*
 * ravyn_arm64e_el1_shim.c — Pure-EL1 arm64e (PAC/ARMv8.3+) Compatibility Shim for macOS 27.2.1 vma2
 *
 * Runs purely inside XNU at EL1 (HCR_EL2.VM = 0 — ZERO Stage-2 microKVM overhead!).
 * Hooked at sleh_synchronous ESR_EC == 0 (0xfffffe000a0a450c) so syscalls, page faults,
 * interrupts, and all normal ARMv8.2-A instructions incur literally ZERO extra instructions.
 *
 * Tier 1 (Fast Path): On the first EL0 PAC/ARMv8.3 fault in a 16 KiB code page, rewrites all
 *   1-to-1 PAC instructions in that physical page in place via XNU's phystokv direct map,
 *   flushes D/I caches, and returns 0 with PC unchanged. Every 16 KiB code page traps AT MOST
 *   ONCE and runs at 100% native Cortex-A76 speed forever!
 * Tier 3 (Fallback): Emulates non-1:1 instructions (LDRAA/LDRAB, LDAPUR/STLUR, etc.) in place
 *   and advances PC += 4.
 */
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
    uint32_t pad;
    uint64_t far;
    uint32_t esr;
} __attribute__((packed)) arm_saved_state64_t;

/* XNU vma2 (26B131) phystokv @ 0xfffffe000a09e740 */
typedef uint64_t (*phystokv_fn_t)(uint64_t pa);
#define VMA2_PHYSTOKV_VA 0xfffffe000a09e740ULL

static inline uint64_t get_reg(const arm_saved_state64_t *ss, uint32_t r) {
    if (r < 29) return ss->x[r];
    if (r == 29) return ss->fp;
    if (r == 30) return ss->lr;
    return 0ULL; /* XZR */
}

static inline uint64_t get_reg_sp(const arm_saved_state64_t *ss, uint32_t r) {
    if (r < 29) return ss->x[r];
    if (r == 29) return ss->fp;
    if (r == 30) return ss->lr;
    return ss->sp;
}

static inline void set_reg(arm_saved_state64_t *ss, uint32_t r, uint64_t v) {
    if (r < 29) ss->x[r] = v;
    else if (r == 29) ss->fp = v;
    else if (r == 30) ss->lr = v;
}

static inline void set_reg_sp(arm_saved_state64_t *ss, uint32_t r, uint64_t v) {
    if (r < 29) ss->x[r] = v;
    else if (r == 29) ss->fp = v;
    else if (r == 30) ss->lr = v;
    else ss->sp = v;
}

static inline uint64_t translate_el0_read(uint64_t va) {
    uint64_t par = 1;
    __asm__ volatile(
        "at s1e0r, %1\n"
        "isb\n"
        "mrs %0, par_el1\n"
        : "=r"(par) : "r"(va) : "memory"
    );
    if (par & 1ULL) return 0ULL;
    return (par & 0x0000fffffffff000ULL) | (va & 0xfffULL);
}

static inline uint64_t translate_el0_write(uint64_t va) {
    uint64_t par = 1;
    __asm__ volatile(
        "at s1e0w, %1\n"
        "isb\n"
        "mrs %0, par_el1\n"
        : "=r"(par) : "r"(va) : "memory"
    );
    if (par & 1ULL) return 0ULL;
    return (par & 0x0000fffffffff000ULL) | (va & 0xfffULL);
}

static inline uint64_t call_phystokv(uint64_t pa) {
    phystokv_fn_t fn = (phystokv_fn_t)VMA2_PHYSTOKV_VA;
    return fn(pa);
}

static inline int tier1_rewrite_word(uint32_t w, uint32_t *out) {
    /* RETAA (0xd65f0bff) / RETAB (0xd65f0fff) -> RET (0xd65f03c0) */
    if (w == 0xd65f0bffu || w == 0xd65f0fffu) {
        *out = 0xd65f03c0u;
        return 1;
    }
    /* BLRAAZ / BLRABZ -> BLR Xn */
    if ((w & 0xfffffc1fu) == 0xd63f081fu || (w & 0xfffffc1fu) == 0xd63f0c1fu) {
        uint32_t rn = (w >> 5) & 31u;
        *out = 0xd63f0000u | (rn << 5);
        return 1;
    }
    /* BLRAA / BLRAB -> BLR Xn */
    if ((w & 0xfffffc00u) == 0xd73f0800u || (w & 0xfffffc00u) == 0xd73f0c00u) {
        uint32_t rn = (w >> 5) & 31u;
        *out = 0xd63f0000u | (rn << 5);
        return 1;
    }
    /* BRAAZ / BRABZ -> BR Xn */
    if ((w & 0xfffffc1fu) == 0xd61f081fu || (w & 0xfffffc1fu) == 0xd61f0c1fu) {
        uint32_t rn = (w >> 5) & 31u;
        *out = 0xd61f0000u | (rn << 5);
        return 1;
    }
    /* BRAA / BRAB -> BR Xn */
    if ((w & 0xfffffc00u) == 0xd71f0800u || (w & 0xfffffc00u) == 0xd71f0c00u) {
        uint32_t rn = (w >> 5) & 31u;
        *out = 0xd61f0000u | (rn << 5);
        return 1;
    }
    /* PACIA/IB/DA/DB, AUTIA/IB/DA/DB, PACIZA/B/DZA/B, AUTIZA/B/DZA/B, XPACI, XPACD -> NOP */
    if ((w & 0xffffc000u) == 0xdac10000u || (w & 0xfffff800u) == 0xdac14000u) {
        *out = 0xd503201fu;
        return 1;
    }
    /* PACGA Xd, Xn, Xm -> MOV Xd, XZR */
    if ((w & 0xffe0fc00u) == 0x9ac03000u) {
        uint32_t rd = w & 31u;
        *out = 0xaa1f03e0u | rd;
        return 1;
    }
    /* SB (0xd50330ff) -> ISB (0xd5033fdf) */
    if (w == 0xd50330ffu) {
        *out = 0xd5033fdfu;
        return 1;
    }
    /* MSR/MRS DIT, SSBS, TCO (ARMv8.4/8.5) */
    if ((w & 0xffffffe0u) == 0xd51b42a0u || (w & 0xffffffe0u) == 0xd51b42c0u ||
        (w & 0xffffffe0u) == 0xd51b42e0u || (w & 0xfffff0ffu) == 0xd503409fu ||
        (w & 0xfffff0ffu) == 0xd50340bfu || (w & 0xfffff0ffu) == 0xd50340dfu) {
        *out = 0xd503201fu; /* NOP */
        return 1;
    }
    if ((w & 0xffffffe0u) == 0xd53b42a0u || (w & 0xffffffe0u) == 0xd53b42c0u ||
        (w & 0xffffffe0u) == 0xd53b42e0u) {
        uint32_t rt = w & 31u;
        *out = 0xaa1f03e0u | rt; /* MOV Xt, XZR */
        return 1;
    }
    return 0;
}

static void flush_code_page(uint64_t kva_page, uint64_t uva_page) {
    /* Clean D-cache by VA to PoU for the kernel alias, invalidate I-cache for the user VA */
    for (uint64_t off = 0; off < 0x4000ULL; off += 64ULL) {
        uint64_t ka = kva_page + off;
        __asm__ volatile("dc cvau, %0" :: "r"(ka) : "memory");
    }
    __asm__ volatile("dsb ish" ::: "memory");
    /* Invalidate I-cache globally (PoU, inner shareable) so every core & alias sees new insns */
    __asm__ volatile("ic ialluis\ndsb ish\nisb" ::: "memory");
    (void)uva_page;
}

/*
 * Entry point placed at 0xfffffe000a864100 in __TEXT_EXEC trailing space.
 * Returns 0 if handled (sleh_synchronous returns immediately to EL0),
 * returns 1 if not handled (fall through to normal XNU SIGILL).
 */
__attribute__((section(".text.entry")))
int ravyn_arm64e_el1_shim(arm_saved_state64_t *ss, uint32_t esr) {
    (void)esr;
    /* Only handle 64-bit EL0 (flavor == 0x15 / ARM_SAVED_STATE64 and CPSR.M[3:0] == 0) */
    if (ss->flavor != 0x15u) return 1;
    if ((ss->cpsr & 0xfu) != 0u) return 1;

    uint64_t pc = ss->pc;
    if ((pc & 3ULL) != 0ULL) return 1;

    uint64_t pa = translate_el0_read(pc);
    if (pa == 0ULL) return 1;

    uint64_t kva = call_phystokv(pa);
    if (kva == 0ULL) return 1;

    uint32_t w = *(volatile uint32_t *)kva;
    uint32_t repl = 0;

    /* === TIER 1: 1-to-1 in-place rewrite of the entire 16 KiB code page === */
    if (tier1_rewrite_word(w, &repl)) {
        /* Verify kernel direct map is writable before modifying */
        uint64_t kva_page = kva & ~0x3fffULL;
        uint64_t par_w = 1;
        __asm__ volatile("at s1e1w, %1\nisb\nmrs %0, par_el1\n" : "=r"(par_w) : "r"(kva_page) : "memory");
        if ((par_w & 1ULL) == 0ULL) {
            volatile uint32_t *p = (volatile uint32_t *)kva_page;
            uint32_t cnt = 0;
            for (uint32_t i = 0; i < 4096u; ++i) {
                uint32_t iw = p[i];
                uint32_t ir = 0;
                if (tier1_rewrite_word(iw, &ir)) {
                    p[i] = ir;
                    cnt++;
                }
            }
            flush_code_page(kva_page, pc & ~0x3fffULL);
            /* Optional boot trace of first few translated EL0 pages (capped in EL2) */
            register uint64_t r0 __asm__("x0") = 0x77770002ULL;
            register uint64_t r1 __asm__("x1") = pc;
            register uint64_t r2 __asm__("x2") = (uint64_t)w;
            register uint64_t r3 __asm__("x3") = (uint64_t)cnt;
            __asm__ volatile("hvc #0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r3));
            /* Re-execute PC directly as native ARMv8.2-A! */
            return 0;
        }
        /* Fallback if somehow read-only in direct map: emulate single instruction */
        if (w == 0xd65f0bffu || w == 0xd65f0fffu) {
            ss->pc = ss->lr;
            return 0;
        }
        if ((w & 0xfffffc1fu) == 0xd63f081fu || (w & 0xfffffc1fu) == 0xd63f0c1fu ||
            (w & 0xfffffc00u) == 0xd73f0800u || (w & 0xfffffc00u) == 0xd73f0c00u) {
            uint32_t rn = (w >> 5) & 31u;
            uint64_t tgt = get_reg(ss, rn);
            ss->lr = pc + 4ULL;
            ss->pc = tgt;
            return 0;
        }
        if ((w & 0xfffffc1fu) == 0xd61f081fu || (w & 0xfffffc1fu) == 0xd61f0c1fu ||
            (w & 0xfffffc00u) == 0xd71f0800u || (w & 0xfffffc00u) == 0xd71f0c00u) {
            uint32_t rn = (w >> 5) & 31u;
            ss->pc = get_reg(ss, rn);
            return 0;
        }
        if ((w & 0xffe0fc00u) == 0x9ac03000u) {
            set_reg(ss, w & 31u, 0ULL);
        }
        ss->pc = pc + 4ULL;
        return 0;
    }

    /* === TIER 3: Non-1:1 ARMv8.3/8.4 instructions === */

    /* 1. LDRAA / LDRAB: 1111_1000_0M1S_iiii_iiii_iW10_nnnn_tttt
     *    mask = 0xff200400, match = 0xf8200400 */
    if ((w & 0xff200400u) == 0xf8200400u) {
        uint32_t rt = w & 31u;
        uint32_t rn = (w >> 5) & 31u;
        uint32_t wb = (w >> 11) & 1u;
        uint32_t imm9 = (w >> 12) & 0x1ffu;
        uint32_t sbit = (w >> 22) & 1u;
        int64_t simm = (int64_t)((sbit << 9) | imm9);
        if (sbit) simm |= ~0x3ffLL;
        uint64_t addr = get_reg_sp(ss, rn) + (uint64_t)(simm * 8LL);
        /* Note: if crossing 4K boundary or unmapped, return 1 -> let normal fault happen */
        uint64_t dpa = translate_el0_read(addr);
        if (dpa == 0ULL) return 1;
        uint64_t dkva = call_phystokv(dpa);
        if (dkva == 0ULL) return 1;
        uint64_t val = *(const volatile uint64_t *)dkva;
        set_reg(ss, rt, val);
        if (wb) set_reg_sp(ss, rn, addr);
        ss->pc = pc + 4ULL;
        return 0;
    }

    /* 2. FEAT_LRCPC2: LDAPUR / STLUR (size 8/16/32/64-bit, unsigned/signed)
     *    Encoding: ss_011001_oo_0_iiiiiiiii_00_nnnnn_ttttt
     *    mask = 0x3f200c00, match = 0x19000000 */
    if ((w & 0x3f200c00u) == 0x19000000u) {
        uint32_t sz   = (w >> 30) & 3u;
        uint32_t opc  = (w >> 22) & 3u;
        uint32_t imm9 = (w >> 12) & 0x1ffu;
        int64_t simm  = (imm9 & 0x100u) ? (int64_t)(imm9 | ~0x1ffULL) : (int64_t)imm9;
        uint32_t rn   = (w >> 5) & 31u;
        uint32_t rt   = w & 31u;
        uint64_t addr = get_reg_sp(ss, rn) + (uint64_t)simm;
        uint32_t nbytes = 1u << sz;
        /* Keep simple: handle non-page-crossing accesses */
        if (((addr & 0xfffULL) + nbytes) <= 0x1000ULL) {
            if (opc == 0u) {
                /* STLUR */
                __asm__ volatile("dmb ish" ::: "memory");
                uint64_t dpa = translate_el0_write(addr);
                if (dpa == 0ULL) return 1;
                uint64_t dkva = call_phystokv(dpa);
                if (dkva == 0ULL) return 1;
                uint64_t v = get_reg(ss, rt);
                if (sz == 0) *(volatile uint8_t *)dkva = (uint8_t)v;
                else if (sz == 1) *(volatile uint16_t *)dkva = (uint16_t)v;
                else if (sz == 2) *(volatile uint32_t *)dkva = (uint32_t)v;
                else *(volatile uint64_t *)dkva = v;
                __asm__ volatile("dmb ish" ::: "memory");
                ss->pc = pc + 4ULL;
                return 0;
            } else {
                /* LDAPUR / LDAPURS* */
                uint64_t dpa = translate_el0_read(addr);
                if (dpa == 0ULL) return 1;
                uint64_t dkva = call_phystokv(dpa);
                if (dkva == 0ULL) return 1;
                uint64_t v = 0;
                if (sz == 0) {
                    uint8_t b = *(const volatile uint8_t *)dkva;
                    v = (opc == 1u) ? (uint64_t)b : (opc == 2u) ? (uint64_t)(int64_t)(int8_t)b : (uint64_t)(uint32_t)(int32_t)(int8_t)b;
                } else if (sz == 1) {
                    uint16_t h = *(const volatile uint16_t *)dkva;
                    v = (opc == 1u) ? (uint64_t)h : (opc == 2u) ? (uint64_t)(int64_t)(int16_t)h : (uint64_t)(uint32_t)(int32_t)(int16_t)h;
                } else if (sz == 2) {
                    uint32_t d = *(const volatile uint32_t *)dkva;
                    v = (opc == 1u) ? (uint64_t)d : (uint64_t)(int64_t)(int32_t)d;
                } else {
                    v = *(const volatile uint64_t *)dkva;
                }
                __asm__ volatile("dmb ish" ::: "memory");
                set_reg(ss, rt, v);
                ss->pc = pc + 4ULL;
                return 0;
            }
        }
    }

    /* Unhandled EL0 EC=0 opcode: log first 16 via HVC before normal SIGILL */
    {
        register uint64_t r0 __asm__("x0") = 0x77770001ULL;
        register uint64_t r1 __asm__("x1") = pc;
        register uint64_t r2 __asm__("x2") = (uint64_t)w;
        register uint64_t r3 __asm__("x3") = pa;
        __asm__ volatile("hvc #0" : "+r"(r0) : "r"(r1), "r"(r2), "r"(r3));
    }
    return 1;
}
