/* SPDX-License-Identifier: MIT
 * malum_el2_rk3588.c — RK3588 EL2 Micro-Hypervisor for macOS 27.2.1 (26B131) vma2 on Radxa ROCK 5B.
 *
 * Design invariants:
 *   - HCR_EL2.VM = 0 ALWAYS (zero Stage-2 overhead; native EL1 16 KiB hardware MMU).
 *   - Preserves real RK3588 hardware MPIDR_EL1 (Aff1 = 0..7) in VMPIDR_EL2 so XNU and AppleARMGICv3
 *     match ARM GIC-600 GICR_TYPER affinity values and route SGIs natively.
 *   - Validates every PSCI_CPU_ON target through rk3588_topology.h before forwarding to TF-A BL31.
 *   - Enables GICv3 system register access for EL1 (ICC_SRE_EL2 = 0xf, ICH_HCR_EL2 = 0).
 */
#include <stdint.h>

#include "rk3588_topology.h"

#ifndef MALUM_UART_BASE
#define MALUM_UART_BASE 0xfeb50000ULL /* RK3588 UART2 (DW-APB-UART, 1.5 Mbaud) */
#endif
#ifndef MALUM_BOOT_MPIDR
#define MALUM_BOOT_MPIDR 0x000ULL
#endif
#ifndef MALUM_ALLOWED_MPIDR_MASK
#define MALUM_ALLOWED_MPIDR_MASK 0x01u /* Default: cpu_l0 (0x000) only */
#endif
#ifndef EL2_DRAM_LO_BOUND
#define EL2_DRAM_LO_BOUND 0x40000000ULL
#endif
#ifndef EL2_DRAM_HI_BOUND
#define EL2_DRAM_HI_BOUND 0xec000000ULL
#endif
#ifndef MALUM_KC_PA
#define MALUM_KC_PA 0x43004000ULL
#endif
#ifndef MALUM_BA_PA
#define MALUM_BA_PA 0x48280000ULL
#endif
#ifndef KERNEL_ENTRY_PA
#define KERNEL_ENTRY_PA (MALUM_KC_PA + (0x09ed0480ULL - 0x07004000ULL))
#endif

#define UART_BASE MALUM_UART_BASE
#define GICD_BASE 0xfe600000ULL
#define GICR_BASE 0xfe680000ULL
#define MAX_CPUS RK3588_MAX_CPUS
#define BOOT_ARGS_PA MALUM_BA_PA

#define HCR_TID1 (1ULL << 16)
#define HCR_TSC (1ULL << 19)
#define HCR_TIDCP (1ULL << 20)
#define HCR_RW (1ULL << 31)

#define MALUM_HVC_EL0_UNHANDLED 0x77770001ULL
#define MALUM_HVC_EL0_TIER1 0x77770002ULL
#define MALUM_HVC_BREADCRUMB 0x77770003ULL
#define MALUM_HVC_TIMER_RELAY_ACK 0x77770007ULL

static volatile uint64_t g_cpu_entry[MAX_CPUS];
static volatile uint64_t g_cpu_ctx[MAX_CPUS];

static inline void uart_putc(char c) {
    volatile uint32_t *thr = (volatile uint32_t *)(UART_BASE + 0x00);
    volatile uint32_t *lsr = (volatile uint32_t *)(UART_BASE + 0x14);
    while ((*lsr & (1u << 5)) == 0u) {
    } /* LSR.THRE */
    *thr = (uint32_t)(unsigned char)c;
}

static void uart_puts(const char *s) {
    while (*s) {
        if (*s == '\n') uart_putc('\r');
        uart_putc(*s++);
    }
}

static void uart_flush(void) {
    volatile uint32_t *lsr = (volatile uint32_t *)(UART_BASE + 0x14);
    for (uint32_t i = 0; i < 1000000u && ((*lsr & (1u << 6)) == 0u); ++i) { /* LSR.TEMT */
        __asm__ volatile("yield");
    }
}

static void uart_hex(uint64_t v) {
    static const char h[] = "0123456789abcdef";
    uart_puts("0x");
    for (int i = 60; i >= 0; i -= 4)
        uart_putc(h[(v >> i) & 0xf]);
}

typedef struct {
    uint64_t x[31];
    uint64_t elr;
    uint64_t spsr;
} TrapFrame;

static uint32_t g_sysreg_logs = 0;
static uint32_t g_hvc_logs = 0;
static uint32_t g_t1_logs = 0;
static uint32_t g_unhandled_el0_logs = 0;

static inline uint64_t read_cntfrq(void) {
    uint64_t v = 0;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
    return v;
}

static void el2_setup_cpu(uint64_t cpu_id) {
    uint64_t midr = 0;
    __asm__ volatile("mrs %0, midr_el1" : "=r"(midr));
    uint64_t hcr = HCR_RW | HCR_TIDCP | HCR_TSC;
#ifdef MALUM_ROSETTA_AIDR
    hcr |= HCR_TID1;
#endif
    uint64_t hz = read_cntfrq();
    if (hz != 24000000ULL) {
        uart_puts("[RK3588-EL2 FATAL] Expected 24 MHz CNTFRQ, slot=");
        uart_hex(cpu_id);
        uart_puts(" CNTFRQ=");
        uart_hex(hz);
        uart_puts("\n");
        uart_flush();
        for (;;)
            __asm__ volatile("wfe");
    }
    __asm__ volatile("msr hcr_el2, %0" ::"r"(hcr));
    __asm__ volatile("msr cnthctl_el2, %0" ::"r"(3ULL));
    __asm__ volatile("msr cntvoff_el2, %0" ::"r"(0ULL));
    __asm__ volatile("msr cptr_el2, %0" ::"r"(0x33ffULL));
    __asm__ volatile("msr vpidr_el2, %0" ::"r"(midr));

    uint64_t hw_mpidr = 0;
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(hw_mpidr));
    __asm__ volatile("msr vmpidr_el2, %0" ::"r"(hw_mpidr));

    uint64_t pfr0 = 0;
    __asm__ volatile("mrs %0, id_aa64pfr0_el1" : "=r"(pfr0));
    if (((pfr0 >> 24) & 0xfULL) != 0ULL) {
        __asm__ volatile("msr S3_4_C12_C9_5, %0" ::"r"(0xfULL)); /* ICC_SRE_EL2 */
        __asm__ volatile("msr S3_4_C12_C11_0, %0" ::"r"(0ULL));  /* ICH_HCR_EL2 */
    }
    __asm__ volatile("msr sctlr_el1, %0" ::"r"(0x30d00800ULL));
    __asm__ volatile("msr cpacr_el1, %0" ::"r"(3ULL << 20));
    __asm__ volatile("isb");
}

/* Clean physical address range [pa, pa+len) from boot CPU PIPT caches to PoC so secondary cores
 * starting with SCTLR_EL1.M=0 see ResetHandlerData, CpuDataEntries, cpu_data_t, and cpu_ttep. */
static void el2_clean_poc_range(uint64_t pa, uint64_t len) {
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uint64_t stride = 4ULL << ((ctr >> 16) & 0xfULL);
    uint64_t p = pa & ~(stride - 1ULL);
    uint64_t end = pa + len;
    while (p < end) {
        __asm__ volatile("dc civac, %0" ::"r"(p) : "memory");
        p += stride;
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static void el2_flush_xnu_smp_handoff(void) {
    const uint64_t reset_data_pa = MALUM_KC_PA + 0x0088c000ULL;
    const uint64_t boot_args_pa = MALUM_KC_PA + 0x008a0c40ULL;
    const uint64_t boot_pt_pa = MALUM_KC_PA + 0x008a4000ULL;
    const uint64_t cpu_ttep_pa = MALUM_KC_PA + 0x0092c000ULL;

    el2_clean_poc_range(reset_data_pa, 0x100ULL);
    el2_clean_poc_range(boot_args_pa, 0x1000ULL);
    el2_clean_poc_range(boot_pt_pa, 0x20000ULL);
    el2_clean_poc_range(cpu_ttep_pa, 0x100ULL);

    uint64_t entries_pa = *(volatile uint64_t *)(reset_data_pa + 8ULL);
    if (entries_pa >= EL2_DRAM_LO_BOUND && entries_pa < EL2_DRAM_HI_BOUND) {
        el2_clean_poc_range(entries_pa, 0x200ULL);
        for (uint32_t i = 0; i < 32u; ++i) {
            uint64_t cd_pa = *(volatile uint64_t *)(entries_pa + (uint64_t)i * 16ULL);
            if (cd_pa >= EL2_DRAM_LO_BOUND && cd_pa < EL2_DRAM_HI_BOUND) {
                el2_clean_poc_range(cd_pa, 0x1000ULL);
            }
        }
    }
}

extern void el2_secondary_trampoline(void);
extern void enter_el1_kernel(uint64_t entry_pa, uint64_t x0_arg);
extern void _start(void);

static inline uint64_t psci_smc4(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3) {
    register uint64_t x0 __asm__("x0") = a0;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = a2;
    register uint64_t x3 __asm__("x3") = a3;
    __asm__ volatile("smc #0" : "+r"(x0) : "r"(x1), "r"(x2), "r"(x3) : "memory");
    return x0;
}

void el2_handle_unhandled(TrapFrame *tf) {
    uint64_t esr = 0, far = 0;
    __asm__ volatile("mrs %0, esr_el2" : "=r"(esr));
    __asm__ volatile("mrs %0, far_el2" : "=r"(far));
    uart_puts("\n[RK3588-EL2 UNHANDLED] ESR=");
    uart_hex(esr);
    uart_puts(" ELR=");
    uart_hex(tf->elr);
    uart_puts(" FAR=");
    uart_hex(far);
    uart_puts("\n");
    uart_flush();
    for (;;)
        __asm__ volatile("wfe");
}

void el2_handle_irq(TrapFrame *tf) {
    el2_handle_unhandled(tf);
}

void el2_handle_sync(TrapFrame *tf) {
    uint64_t esr = 0, far = 0;
    __asm__ volatile("mrs %0, esr_el2" : "=r"(esr));
    __asm__ volatile("mrs %0, far_el2" : "=r"(far));
    uint32_t ec = (uint32_t)((esr >> 26) & 0x3f);
    uint32_t iss = (uint32_t)(esr & 0x1ffffff);

    if (ec == 0x18u) {
        uint32_t is_read = iss & 1u;
        uint32_t rt = (iss >> 5) & 31u;
#ifdef MALUM_ROSETTA_AIDR
        {
            uint32_t op0 = (iss >> 20) & 3u, op2 = (iss >> 17) & 7u, op1 = (iss >> 14) & 7u;
            uint32_t crn = (iss >> 10) & 15u, crm = (iss >> 1) & 15u;
            if (is_read && op0 == 3u && crn == 0u && crm == 0u &&
                ((op1 == 1u && op2 == 7u) || (op1 == 0u && op2 == 6u))) {
                uint64_t v = 0;
                if (op1 == 1u) {
                    v = 0x980200ULL;
                } else {
                    __asm__ volatile("mrs %0, revidr_el1" : "=r"(v));
                }
                if (rt < 31) tf->x[rt] = v;
                tf->elr += 4;
                return;
            }
        }
#endif
        if (g_sysreg_logs < 24) {
            g_sysreg_logs++;
            uart_puts("[EL2 SYSREG] ");
            uart_puts(is_read ? "MRS " : "MSR ");
            uart_hex(iss);
            uart_puts(" @ ");
            uart_hex(tf->elr);
            uart_puts("\n");
        }
        if (is_read && rt < 31) tf->x[rt] = 0;
        tf->elr += 4;
        return;
    }

    if (ec == 0x16u || ec == 0x17u) {
        uint64_t fid = tf->x[0];
        if (fid == MALUM_HVC_TIMER_RELAY_ACK) {
            tf->x[0] = 0ULL;
        } else if (fid == 0xc4000003ULL) {
            /* PSCI_CPU_ON(target_mpidr, entry_pa, context_id) */
            uint64_t target_mpidr = tf->x[1];
            uint64_t entry = tf->x[2];
            uint64_t ctx = tf->x[3];
            uart_puts("[EL2 SMP] PSCI_CPU_ON mpidr=");
            uart_hex(target_mpidr);
            uart_puts(" entry=");
            uart_hex(entry);
            uart_puts(" ctx=");
            uart_hex(ctx);
            uart_puts("\n");
            int slot = -1;
            int64_t admit = rk3588_validate_cpu_on(target_mpidr, MALUM_BOOT_MPIDR, MALUM_ALLOWED_MPIDR_MASK,
                                                   g_cpu_entry, &slot);
            if (admit == RK3588_PSCI_SUCCESS) {
                const uint64_t u_slot = (uint64_t)slot;
                g_cpu_ctx[u_slot] = ctx;
                __asm__ volatile("dmb ishst" ::: "memory");
                g_cpu_entry[u_slot] = entry;
                __asm__ volatile("dsb ishst" ::: "memory");
                __asm__ volatile("dc civac, %0\ndc civac, %1\ndsb sy" ::"r"(&g_cpu_ctx[u_slot]),
                                 "r"(&g_cpu_entry[u_slot])
                                 : "memory");
                el2_flush_xnu_smp_handoff();
                uint64_t psci_mpidr = target_mpidr & RK3588_MPIDR_AFF_MASK;
                uint64_t rc = psci_smc4(0xc4000003ULL, psci_mpidr,
                                        (uint64_t)(uintptr_t)el2_secondary_trampoline, u_slot);
                uart_puts("[EL2 SMP] smc PSCI_CPU_ON rc=");
                uart_hex(rc);
                uart_puts("\n");
                if (rc != 0ULL && rc != (uint64_t)-4LL) {
                    g_cpu_entry[u_slot] = 0ULL;
                    g_cpu_ctx[u_slot] = 0ULL;
                    __asm__ volatile("dc civac, %0\ndc civac, %1\ndsb sy" ::"r"(&g_cpu_ctx[u_slot]),
                                     "r"(&g_cpu_entry[u_slot])
                                     : "memory");
                    tf->x[0] = rc;
                } else {
                    __asm__ volatile("sev" ::: "memory");
                    tf->x[0] = 0ULL;
                }
            } else {
                uart_puts("[EL2 SMP] PSCI_CPU_ON rejected rc=");
                uart_hex((uint64_t)admit);
                uart_puts("\n");
                tf->x[0] = (uint64_t)admit;
            }
        } else if (fid == MALUM_HVC_BREADCRUMB) {
            uart_puts("[BREADCRUMB] id=");
            uart_hex(tf->x[1]);
            uart_puts(" a0=");
            uart_hex(tf->x[2]);
            uart_puts(" a1=");
            uart_hex(tf->x[3]);
            uart_puts("\n");
            tf->x[0] = 0ULL;
        } else if (fid == MALUM_HVC_EL0_TIER1) {
            if (g_t1_logs < 12) {
                g_t1_logs++;
                uart_puts("[EL1-(e) TIER1] pc=");
                uart_hex(tf->x[1]);
                uart_puts(" insn=");
                uart_hex(tf->x[2]);
                uart_puts(" page_rewrites=");
                uart_hex(tf->x[3]);
                uart_puts("\n");
            }
            tf->x[0] = 0ULL;
        } else if (fid == MALUM_HVC_EL0_UNHANDLED) {
            if (g_unhandled_el0_logs < 24) {
                g_unhandled_el0_logs++;
                uart_puts("[EL1-(e) UNHANDLED EL0] pc=");
                uart_hex(tf->x[1]);
                uart_puts(" insn=");
                uart_hex(tf->x[2]);
                uart_puts(" pa=");
                uart_hex(tf->x[3]);
                uart_puts("\n");
            }
            tf->x[0] = 0ULL;
        } else if ((fid & 0xffff0000ULL) == 0xc1000000ULL) {
            tf->x[0] = 0ULL;
        } else if (fid == 0x84000008ULL || fid == 0x84000009ULL) {
            uart_puts(fid == 0x84000008ULL ? "[EL2] PSCI SYSTEM_OFF\n" : "[EL2] PSCI SYSTEM_RESET\n");
            uart_flush();
            uint64_t rc = psci_smc4(fid, 0ULL, 0ULL, 0ULL);
            uart_puts("[EL2] PSCI rc=");
            uart_hex(rc);
            uart_puts("\n");
            uart_flush();
            tf->x[0] = rc;
        } else if (fid == 0x84000000ULL) {
            tf->x[0] = 0x00010001ULL; /* PSCI 1.1 */
        } else if (fid == 0x8400000aULL) {
            tf->x[0] = (tf->x[1] == 0xc4000003ULL || tf->x[1] == 0x84000008ULL || tf->x[1] == 0x84000009ULL)
                           ? 0ULL
                           : (uint64_t)-1LL;
        } else if (ec == 0x17u && fid == 0x82000010ULL) {
            /* Forward ARM SCMI SMC doorbell (/firmware/scmi arm,smc-id) to TF-A. */
            tf->x[0] = psci_smc4(fid, tf->x[1], tf->x[2], tf->x[3]);
        } else {
            if (g_hvc_logs < 8) {
                g_hvc_logs++;
                uart_puts("[EL2 HVC/SMC] fid=");
                uart_hex(fid);
                uart_puts(" @ ");
                uart_hex(tf->elr);
                uart_puts("\n");
            }
            tf->x[0] = (uint64_t)-1LL;
        }
        if (ec == 0x17u) tf->elr += 4;
        return;
    }

    uart_puts("\n[RK3588-EL2 UNEXPECTED SYNC] EC=");
    uart_hex(ec);
    uart_puts(" ESR=");
    uart_hex(esr);
    uart_puts(" ELR=");
    uart_hex(tf->elr);
    uart_puts(" FAR=");
    uart_hex(far);
    uart_puts("\n");
    uart_flush();
    for (;;)
        __asm__ volatile("wfe");
}

#if MALUM_BOOT_MPIDR != 0
/* Reset core cpu_l0 (0x000) pivots boot to MALUM_BOOT_MPIDR (e.g. A76 0x400) via PSCI_CPU_ON
 * and then powers itself down via PSCI_CPU_OFF so only the selected topology enters XNU. */
void el2_rk3588_handoff_to_boot_cpu(void) {
    uart_puts("\n[RK3588-EL2] Pivoting boot from cpu_l0 (0x0) -> target MPIDR=");
    uart_hex(MALUM_BOOT_MPIDR);
    uart_puts("\n");
    uart_flush();
    uint64_t rc = psci_smc4(0xc4000003ULL, MALUM_BOOT_MPIDR, (uint64_t)(uintptr_t)_start, 0ULL);
    if (rc != 0ULL) {
        uart_puts("[RK3588-EL2 FATAL] Boot pivot PSCI_CPU_ON failed rc=");
        uart_hex(rc);
        uart_puts("\n");
        uart_flush();
        for (;;)
            __asm__ volatile("wfe");
    }
    (void)psci_smc4(0x84000002ULL, 0ULL, 0ULL, 0ULL);
    for (;;)
        __asm__ volatile("wfe");
}
#endif

static void rk3588_log_cpu_and_gic_inventory(uint64_t slot) {
    uint64_t midr = 0, mpidr = 0, mmfr0 = 0, pfr0 = 0, isar0 = 0, isar1 = 0, ctr = 0, cntfrq = 0;
    __asm__ volatile("mrs %0, midr_el1" : "=r"(midr));
    __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
    __asm__ volatile("mrs %0, id_aa64mmfr0_el1" : "=r"(mmfr0));
    __asm__ volatile("mrs %0, id_aa64pfr0_el1" : "=r"(pfr0));
    __asm__ volatile("mrs %0, id_aa64isar0_el1" : "=r"(isar0));
    __asm__ volatile("mrs %0, id_aa64isar1_el1" : "=r"(isar1));
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(cntfrq));
    uart_puts("[RK3588-EL2] slot=");
    uart_hex(slot);
    uart_puts(" MIDR=");
    uart_hex(midr);
    uart_puts(" MPIDR=");
    uart_hex(mpidr);
    uart_puts(" CNTFRQ=");
    uart_hex(cntfrq);
    uart_puts("\n[RK3588-EL2] MMFR0=");
    uart_hex(mmfr0);
    uart_puts(" PFR0=");
    uart_hex(pfr0);
    uart_puts(" CTR=");
    uart_hex(ctr);
    uart_puts("\n[RK3588-EL2] ISAR0=");
    uart_hex(isar0);
    uart_puts(" ISAR1=");
    uart_hex(isar1);
    uart_puts("\n");

    volatile uint32_t *gicd = (volatile uint32_t *)GICD_BASE;
    const uint64_t gicr_pa = GICR_BASE + (slot << 17);
    volatile uint32_t *gicr_rd = (volatile uint32_t *)gicr_pa;
    volatile uint32_t *gicr_sgi = (volatile uint32_t *)(gicr_pa + 0x10000ULL);
    uint64_t typer = *(volatile uint64_t *)(gicr_pa + 0x08ULL);
    uart_puts("[RK3588-EL2] GICD_CTLR=");
    uart_hex(gicd[0]);
    uart_puts(" GICR_TYPER=");
    uart_hex(typer);
    uart_puts(" WAKER=");
    uart_hex(gicr_rd[0x14 / 4]);
    uart_puts("\n[RK3588-EL2] GICR_IGROUPR0=");
    uart_hex(gicr_sgi[0x80 / 4]);
    uart_puts(" ISENABLER0=");
    uart_hex(gicr_sgi[0x100 / 4]);
    uart_puts(" IPRIORITYR6=");
    uart_hex(gicr_sgi[0x418 / 4]);
    uart_puts("\n");
}

void el2_secondary_main(uint64_t cpu_id) {
    if (cpu_id >= MAX_CPUS) {
        for (;;)
            __asm__ volatile("wfe");
    }
    while (g_cpu_entry[cpu_id] == 0) {
        __asm__ volatile("wfe" ::: "memory");
    }
    __asm__ volatile("dmb ish" ::: "memory");
    uint64_t entry = g_cpu_entry[cpu_id];
    uint64_t ctx = g_cpu_ctx[cpu_id];
    el2_setup_cpu(cpu_id);
    rk3588_log_cpu_and_gic_inventory(cpu_id);
    uart_puts("[EL2 SMP] Secondary CPU online -> EL1 cpu=");
    uart_hex(cpu_id);
    uart_puts("\n");
    enter_el1_kernel(entry, ctx);
}

void el2_main(void) {
    for (uint32_t i = 0; i < MAX_CPUS; ++i) {
        g_cpu_entry[i] = 0ULL;
        g_cpu_ctx[i] = 0ULL;
    }
    g_sysreg_logs = 0u;
    g_hvc_logs = 0u;
    g_t1_logs = 0u;
    g_unhandled_el0_logs = 0u;

    uart_puts("\n============================================================\n");
    int boot_slot = rk3588_mpidr_to_slot(MALUM_BOOT_MPIDR, MALUM_ALLOWED_MPIDR_MASK);
    if (boot_slot < 0) {
        uart_puts("[RK3588-EL2 FATAL] MALUM_BOOT_MPIDR not in MALUM_ALLOWED_MPIDR_MASK\n");
        uart_flush();
        for (;;)
            __asm__ volatile("wfe");
    }
    uart_puts("[RK3588-M27-EL2] Radxa ROCK 5B (RK3588) EL2 Micro-Hypervisor Online!\n");
    uart_puts("[RK3588-M27-EL2] Target: Apple macOS 27.2.1 (26B131) vma2 | boot_mpidr=");
    uart_hex(MALUM_BOOT_MPIDR);
    uart_puts(" mask=");
    uart_hex(MALUM_ALLOWED_MPIDR_MASK);
    uart_puts("\n");

    el2_setup_cpu((uint64_t)boot_slot);
    rk3588_log_cpu_and_gic_inventory((uint64_t)boot_slot);

#ifdef MALUM_M0_PROBE_ONLY
    uart_puts("[RK3588-M0] Hardware inventory complete; halting cleanly (no XNU entry).\n");
    uart_puts("============================================================\n");
    uart_flush();
    for (;;)
        __asm__ volatile("wfe");
#endif

    uart_puts("[RK3588-M27-EL2] Entering macOS 27.2.1 (26B131) EL1 @ ");
    uart_hex(KERNEL_ENTRY_PA);
    uart_puts(" boot_args=");
    uart_hex(BOOT_ARGS_PA);
    uart_puts("\n");
    uart_puts("============================================================\n");
    uart_flush();
    enter_el1_kernel(KERNEL_ENTRY_PA, BOOT_ARGS_PA);
}
