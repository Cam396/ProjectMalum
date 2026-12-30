/* SPDX-License-Identifier: MIT */
/* EL1 guest that runs under boards/raspberry-pi-5/boot/malum_el2.{S,c} on QEMU virt (4x Cortex-A76,
 * GICv2) in place of XNU to test CPU_OFF/CPU_ON cycling, SYSTEM_SUSPEND, WAKE_SPI, WAKE_AT,
 * WAKE_INFO, SLEEP_KIND, SLEEP_ENABLE, watchdog refilling, and the unmodified path without
 * malum_sleep=1. */
#include <stdint.h>

#include "malum_sleep.h"
#include "malum_sleep_power.h"
#include "pi5_watchdog.h"

#define GICD ((volatile uint32_t *)0x08000000UL)
#define UART ((volatile uint32_t *)0x09000000UL)

#define PSCI_FEATURES 0x8400000aULL
#define PSCI_CPU_ON64 0xc4000003ULL
#define PSCI_SYSTEM_OFF 0x84000008ULL
#define PSCI_SYSTEM_RST 0x84000009ULL

#define WAKE_LINE 40u
#define OTHER_LINE 50u
#define CYCLES 40u
#define CONTEXT 0x1122334455667700ULL

#define FAKE_VIRT_BASE 0xfffffe0007000000ULL
#define FAKE_PHYS_BASE 0x44000000ULL
#define FAKE_DT_PA 0x482a0000ULL
#define FAKE_DT_VA (FAKE_VIRT_BASE + (FAKE_DT_PA - FAKE_PHYS_BASE))

#define FAKE_MBOX_MSG 0x48290048u /* its buffer below, channel 8 */
struct fake_hw_regs {
    uint32_t gpio_data;
    uint32_t wdog_rstc;
    uint32_t wdog_cnt;
    uint32_t pad;
    uint32_t mbox[12];
    uint32_t mbox_buf[64];
    uint32_t fan[32];
};

struct fake_dt_prop_12 {
    char name[32];
    uint32_t len;
    uint8_t val[12];
};

struct fake_dt_prop_4 {
    char name[32];
    uint32_t len;
    uint8_t val[4];
};

struct fake_dt_blob {
    uint32_t root_nprops;
    uint32_t root_nchildren;
    struct fake_dt_prop_12 root_name;
    uint32_t def_nprops;
    uint32_t def_nchildren;
    struct fake_dt_prop_12 def_name;
    struct fake_dt_prop_4 def_sleep_disabled;
};

struct fake_boot_args {
    uint16_t revision;
    uint16_t version;
    uint32_t pad0;
    uint64_t virt_base;
    uint64_t phys_base;
    uint64_t mem_size;
    uint64_t top_kd;
    uint64_t video[6];
    uint64_t machine_type;
    uint64_t dt_va;
    uint32_t dt_len;
    char cmdline[1024];
};
_Static_assert(__builtin_offsetof(struct fake_boot_args, virt_base) == 0x08, "virtBase");
_Static_assert(__builtin_offsetof(struct fake_boot_args, phys_base) == 0x10, "physBase");
_Static_assert(__builtin_offsetof(struct fake_boot_args, dt_va) == 0x60, "deviceTreeP");
_Static_assert(__builtin_offsetof(struct fake_boot_args, dt_len) == 0x68, "deviceTreeLength");
_Static_assert(__builtin_offsetof(struct fake_boot_args, cmdline) == 0x6c, "CommandLine");

__attribute__((section(".fake_hw"), used)) volatile struct fake_hw_regs fake_hw = {
    .gpio_data = SLEEP_GPIO_PWR_BIT,
    .wdog_rstc = 0u,
    .wdog_cnt = 0u,
    .mbox = {FAKE_MBOX_MSG}, /* answers at once, but never says that it did anything */
    .fan = {[SLEEP_FAN_RANGE / 4] = 255u, [SLEEP_FAN_DUTY / 4] = 102u},
};
_Static_assert(__builtin_offsetof(struct fake_hw_regs, mbox) == 0x10, "SLEEP_MBOX_PA");
_Static_assert(__builtin_offsetof(struct fake_hw_regs, mbox_buf) == 0x40, "SLEEP_MBOX_BUF_PA");
_Static_assert(__builtin_offsetof(struct fake_hw_regs, fan) == 0x140, "SLEEP_FAN_PWM_PA");

__attribute__((section(".fake_dt"), used)) struct fake_dt_blob fake_dt = {
    .root_nprops = 1u,
    .root_nchildren = 1u,
    .root_name = {.name = "name", .len = 12u, .val = "device-tree"},
    .def_nprops = 2u,
    .def_nchildren = 0u,
    .def_name = {.name = "name", .len = 9u, .val = "defaults"},
    .def_sleep_disabled = {.name = "sleep-disabled", .len = 4u, .val = {0, 0, 0, 0}},
};

__attribute__((section(".boot_args"), used)) struct fake_boot_args boot_args = {
    .revision = 2u,
    .version = 2u,
    .virt_base = FAKE_VIRT_BASE,
    .phys_base = FAKE_PHYS_BASE,
    .dt_va = FAKE_DT_VA,
    .dt_len = (uint32_t)sizeof(struct fake_dt_blob),
    .cmdline = CMDLINE,
};

extern char payload_start[];

static volatile uint32_t arrivals[4];
static volatile uint32_t stay_on[4];
static volatile uint32_t done_no_sleep[4];
static volatile uint32_t suspend_phase;
static volatile uint64_t suspended_at;

#define FAKE_NET_RING_LEN 16u
#define FAKE_NET_DMA_MASK 0x1000000000ULL
#define FAKE_NET_RBOF 2u

struct fake_gem_desc {
    uint32_t addr;
    uint32_t ctrl;
    uint32_t addrh;
    uint32_t resvd;
};

static const uint8_t fake_net_mac[6] = {0x02u, 0x4du, 0x61u, 0x6cu, 0x75u, 0x6du};
static struct fake_gem_desc fake_rx_ring[FAKE_NET_RING_LEN] __attribute__((aligned(16)));
static struct fake_gem_desc fake_rx_snap[FAKE_NET_RING_LEN];
static uint8_t fake_rx_bufs[FAKE_NET_RING_LEN][SLEEP_NET_BUF_SIZE] __attribute__((aligned(16)));

struct hvc_res {
    uint64_t x0, x1, x2, x3;
};

static struct hvc_res hvc5(uint64_t a, uint64_t b, uint64_t c, uint64_t d, uint64_t e) {
    register uint64_t x0 __asm__("x0") = a;
    register uint64_t x1 __asm__("x1") = b;
    register uint64_t x2 __asm__("x2") = c;
    register uint64_t x3 __asm__("x3") = d;
    register uint64_t x4 __asm__("x4") = e;
    __asm__ volatile("hvc #0" : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3) : "r"(x4) : "memory");
    return (struct hvc_res){x0, x1, x2, x3};
}

static struct hvc_res hvc(uint64_t a, uint64_t b, uint64_t c, uint64_t d) {
    return hvc5(a, b, c, d, 0ULL);
}

static uint64_t now(void) {
    uint64_t v;
    __asm__ volatile("isb\nmrs %0, cntpct_el0" : "=r"(v));
    return v;
}

static uint64_t freq(void) {
    uint64_t v;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
    return v;
}

static void print(const char *s) {
    for (; *s; ++s)
        *UART = (uint32_t)(unsigned char)*s;
}

static _Noreturn void fail(const char *what, uint64_t v) {
    print("\nsleep_qemu: FAIL ");
    print(what);
    print(" 0x");
    for (int i = 60; i >= 0; i -= 4)
        *UART = (uint32_t) "0123456789abcdef"[(v >> i) & 15u];
    print("\n");
    hvc(PSCI_SYSTEM_OFF, 0, 0, 0);
    for (;;)
        __asm__ volatile("wfi");
}

#define CHECK(cond, what, val)                                                                               \
    do {                                                                                                     \
        if (!(cond)) fail(what, (uint64_t)(val));                                                            \
    } while (0)

static void check_reset_state(uint64_t context, uint64_t expected) {
    uint64_t el = 0, daif = 0, sctlr = 0;
    __asm__ volatile("mrs %0, CurrentEL\nmrs %1, daif\nmrs %2, sctlr_el1"
                     : "=r"(el), "=r"(daif), "=r"(sctlr));
    CHECK(context == expected, "context", context);
    CHECK(el == 4ULL, "CurrentEL", el);
    CHECK(daif == 0x3c0ULL, "DAIF", daif);
    CHECK((sctlr & 1ULL) == 0ULL, "MMU", sctlr);
}

static int name_matches(const char *field, const char *want) {
    uint32_t i = 0u;
    for (; i < 32u && want[i]; ++i) {
        if (field[i] != want[i]) return 0;
    }
    if (want[i]) return 0;
    for (; i < 32u; ++i) {
        if (field[i] != 0) return 0;
    }
    return 1;
}

static void turn_on(uint64_t core) {
    const uint32_t before = arrivals[core];
    const uint64_t rc = hvc(PSCI_CPU_ON64, core, (uint64_t)(uintptr_t)payload_start, CONTEXT + core).x0;
    CHECK(rc == 0ULL, "cpu_on", rc);
    const uint64_t begin = now();
    while (arrivals[core] == before) {
        CHECK(now() - begin < 5ULL * freq(), "cpu_on timeout", core);
    }
}

static void run_no_sleep(void) {
    CHECK(hvc(PSCI_FEATURES, PSCI_CPU_ON64, 0, 0).x0 == 0ULL, "feat cpu_on", 0);
    CHECK(hvc(PSCI_FEATURES, PSCI_SYSTEM_OFF, 0, 0).x0 == 0ULL, "feat sys_off", 0);
    CHECK(hvc(PSCI_FEATURES, PSCI_SYSTEM_RST, 0, 0).x0 == 0ULL, "feat sys_rst", 0);
    CHECK(hvc(PSCI_FEATURES, PSCI_CPU_OFF, 0, 0).x0 == (uint64_t)-1LL, "feat cpu_off off", 0);
    CHECK(hvc(PSCI_FEATURES, PSCI_SYSTEM_SUSPEND64, 0, 0).x0 == (uint64_t)-1LL, "feat suspend off", 0);
    /* Nobody has asked for sleep: the calls that carry it out stay unanswered. */
#if EXPECT_REFUSE
    CHECK(hvc(MALUM_HVC_SLEEP_ENABLE, 0, 0, 0).x0 == (uint64_t)-1LL, "enable refused", 0);
    CHECK(hvc(MALUM_HVC_SLEEP_KIND, 0, 0, 0).x0 == SLEEP_KIND_NONE, "sleep_kind none", 0);
#else
    CHECK(hvc(MALUM_HVC_SLEEP_KIND, 0, 0, 0).x0 == SLEEP_KIND_LIGHT, "sleep_kind light", 0);
#endif
    CHECK(hvc(PSCI_CPU_OFF, 0, 0, 0).x0 == (uint64_t)-1LL, "cpu_off off", 0);
    CHECK(hvc(PSCI_SYSTEM_SUSPEND64, (uint64_t)(uintptr_t)payload_start, CONTEXT, 0).x0 == (uint64_t)-1LL,
          "suspend off", 0);
    CHECK(name_matches(fake_dt.def_sleep_disabled.name, "sleep-disabled"), "dt untouched", 0);

    for (uint64_t c = 1; c < 4; ++c) {
        turn_on(c);
        const uint64_t begin = now();
        while (!done_no_sleep[c])
            CHECK(now() - begin < 5ULL * freq(), "sec no_sleep", c);
    }
    print("\nsleep_qemu: PASS\n");
    hvc(PSCI_SYSTEM_OFF, 0, 0, 0);
    for (;;)
        __asm__ volatile("wfi");
}

static void run_sleep_phase0(void) {
    CHECK(hvc(PSCI_FEATURES, PSCI_CPU_ON64, 0, 0).x0 == 0ULL, "feat cpu_on", 0);
    CHECK(hvc(PSCI_FEATURES, PSCI_SYSTEM_OFF, 0, 0).x0 == 0ULL, "feat sys_off", 0);
    CHECK(hvc(PSCI_FEATURES, PSCI_SYSTEM_RST, 0, 0).x0 == 0ULL, "feat sys_rst", 0);
    CHECK(hvc(PSCI_FEATURES, 0x84000012ULL, 0, 0).x0 == (uint64_t)-1LL, "feat unknown", 0);

    CHECK(hvc(MALUM_HVC_SLEEP_KIND, 0, 0, 0).x0 == SLEEP_KIND_LIGHT, "sleep_kind", 0);
    struct hvc_res info = hvc(MALUM_HVC_WAKE_INFO, 0, 0, 0);
    CHECK(info.x0 == SLEEP_REASON_NEVER && info.x1 == 0ULL && info.x2 == 0ULL, "wake_info 0", info.x0);

    CHECK(name_matches(fake_dt.def_sleep_disabled.name, "sleep-disabled"), "dt before", 0);
    CHECK(hvc(MALUM_HVC_SLEEP_ENABLE, 0, 0, 0).x0 == 0ULL, "sleep_enable 1", 0);
    CHECK(name_matches(fake_dt.def_sleep_disabled.name, "sleep-disabled~"), "dt after", 0);
    CHECK(hvc(MALUM_HVC_SLEEP_ENABLE, 0, 0, 0).x0 == 0ULL, "sleep_enable 2", 0);
    CHECK(hvc(PSCI_FEATURES, PSCI_CPU_OFF, 0, 0).x0 == 0ULL, "feat cpu_off", 0);
    CHECK(hvc(PSCI_FEATURES, PSCI_SYSTEM_SUSPEND64, 0, 0).x0 == 0ULL, "feat suspend", 0);

    CHECK(hvc(PSCI_CPU_OFF, 0, 0, 0).x0 == PSCI_DENIED, "cpu0 off denied", 0);

    for (uint32_t i = 0; i < CYCLES; ++i) {
        for (uint64_t c = 1; c < 4; ++c)
            turn_on(c);
    }

    stay_on[2] = 1u;
    turn_on(2);
    CHECK(hvc(PSCI_SYSTEM_SUSPEND64, (uint64_t)(uintptr_t)payload_start, CONTEXT, 0).x0 == PSCI_DENIED,
          "suspend busy denied", 0);
    CHECK(hvc(PSCI_CPU_ON64, 2, (uint64_t)(uintptr_t)payload_start, CONTEXT).x0 == PSCI_ALREADY_ON,
          "cpu_on already on", 0);
    stay_on[2] = 0u;

    CHECK(hvc(MALUM_HVC_WAKE_SPI, 27, 1, 0).x0 == (uint64_t)-2LL, "wake_spi low", 0);
    CHECK(hvc(MALUM_HVC_WAKE_SPI, 512, 1, 0).x0 == (uint64_t)-2LL, "wake_spi high", 0);
    CHECK(hvc(MALUM_HVC_WAKE_SPI, WAKE_LINE, 1, 0).x0 == 0ULL, "wake_spi add", 0);
    CHECK(hvc(MALUM_HVC_WAKE_SPI, OTHER_LINE, 1, 0).x0 == 0ULL, "wake_spi add other", 0);
    CHECK(hvc(MALUM_HVC_WAKE_SPI, OTHER_LINE, 0, 0).x0 == 0ULL, "wake_spi del other", 0);

    /* Pend another SPI and an SGI, hold the power button from before sleep, arm watchdog, set deadline. */
    ((volatile uint8_t *)GICD)[0x800 + WAKE_LINE] = 1u;
    ((volatile uint8_t *)GICD)[0x800 + OTHER_LINE] = 1u;
    GICD[0x100 / 4 + OTHER_LINE / 32] = 1u << (OTHER_LINE % 32);
    GICD[0x200 / 4 + OTHER_LINE / 32] = 1u << (OTHER_LINE % 32);
    GICD[0xf00 / 4] = (2u << 24) | 3u;
    __asm__ volatile("dsb sy" ::: "memory");
    fake_hw.gpio_data = 0u; /* held from before sleep: must not wake */
    fake_hw.wdog_rstc = SLEEP_WDOG_FULL_RESET;
    fake_hw.wdog_cnt = 0u;

    suspended_at = now();
    CHECK(hvc(MALUM_HVC_WAKE_AT, suspended_at + freq() / 10ULL, 0, 0).x0 == 0ULL, "wake_at", 0);
    suspend_phase = 1u;
    hvc(PSCI_SYSTEM_SUSPEND64, (uint64_t)(uintptr_t)payload_start, CONTEXT + 1, 0);
    fail("suspend 1 returned", 0);
}

static void run_sleep_phase1(uint64_t context) {
    check_reset_state(context, CONTEXT + 1);
    const uint64_t elapsed = now() - suspended_at;
    CHECK(elapsed >= freq() / 12ULL, "deadline too early", elapsed);
    CHECK(fake_hw.wdog_cnt == PI5_WDOG_FULL, "wdog not refilled", fake_hw.wdog_cnt);
    CHECK(fake_hw.mbox[SLEEP_MBOX_WRITE / 4] == FAKE_MBOX_MSG, "firmware not asked", 0);
    CHECK(fake_hw.fan[SLEEP_FAN_DUTY / 4] == 102u && fake_hw.fan[0] == 0u, "fan touched", 0);
    const uint32_t other_bit = 1u << (OTHER_LINE % 32);
    CHECK((GICD[0x100 / 4 + OTHER_LINE / 32] & other_bit) != 0u, "other enable lost", 0);
    CHECK((GICD[0x200 / 4 + OTHER_LINE / 32] & other_bit) != 0u, "other pend lost", 0);

    struct hvc_res info = hvc(MALUM_HVC_WAKE_INFO, 0, 0, 0);
    CHECK(info.x0 == SLEEP_REASON_TIME, "reason time", info.x0);
    CHECK(info.x1 == 0ULL, "intid time", info.x1);
    CHECK(info.x2 == 1ULL, "count 1", info.x2);

    /* Clear OtherLine, disarm watchdog, release button, pend WakeLine (kept disabled in ISENABLER). */
    GICD[0x180 / 4 + OTHER_LINE / 32] = other_bit;
    GICD[0x280 / 4 + OTHER_LINE / 32] = other_bit;
    fake_hw.gpio_data = SLEEP_GPIO_PWR_BIT;
    fake_hw.wdog_rstc = 0u;
    fake_hw.wdog_cnt = 0u;
    const uint32_t wake_bit = 1u << (WAKE_LINE % 32);
    CHECK((GICD[0x100 / 4 + WAKE_LINE / 32] & wake_bit) == 0u, "wake already enabled", 0);
    GICD[0x200 / 4 + WAKE_LINE / 32] = wake_bit;
    __asm__ volatile("dsb sy" ::: "memory");

    suspend_phase = 2u;
    hvc(PSCI_SYSTEM_SUSPEND64, (uint64_t)(uintptr_t)payload_start, CONTEXT + 2, 0);
    fail("suspend 2 returned", 0);
}

static void init_fake_net_ring(void) {
    for (uint32_t i = 0u; i < FAKE_NET_RING_LEN; ++i) {
        const uint64_t dma = (uint64_t)(uintptr_t)fake_rx_bufs[i] | FAKE_NET_DMA_MASK;
        fake_rx_ring[i].addr = ((uint32_t)dma & ~3u) | (i == FAKE_NET_RING_LEN - 1u ? 2u : 0u);
        fake_rx_ring[i].ctrl = 0u;
        fake_rx_ring[i].addrh = (uint32_t)(dma >> 32);
        fake_rx_ring[i].resvd = 0u;
        fake_rx_snap[i].addr = fake_rx_ring[i].addr;
        fake_rx_snap[i].ctrl = 0u;
        fake_rx_snap[i].addrh = fake_rx_ring[i].addrh;
        fake_rx_snap[i].resvd = 0u;
        for (uint32_t b = 0u; b < 256u; ++b)
            fake_rx_bufs[i][b] = 0u;
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

static void put_non_magic(uint32_t slot, uint8_t tag) {
    uint8_t *b = fake_rx_bufs[slot] + FAKE_NET_RBOF;
    for (uint32_t i = 0u; i < 6u; ++i)
        b[i] = 0xffu;
    b[12] = 0x08u;
    b[13] = 0x00u;
    for (uint32_t i = 14u; i < 160u; ++i)
        b[i] = (uint8_t)((i + tag) & 0x7fu);
    fake_rx_ring[slot].ctrl = SLEEP_NET_RX_WHOLE | 160u;
    fake_rx_ring[slot].addr |= SLEEP_NET_RX_USED;
}

static void put_magic(uint32_t slot) {
    uint8_t *b = fake_rx_bufs[slot] + FAKE_NET_RBOF;
    for (uint32_t i = 0u; i < 6u; ++i)
        b[i] = 0xffu;
    b[12] = 0x08u;
    b[13] = 0x42u;
    for (uint32_t i = 0u; i < 6u; ++i)
        b[14u + i] = 0xffu;
    for (uint32_t r = 0u; r < 16u; ++r) {
        for (uint32_t k = 0u; k < 6u; ++k)
            b[20u + r * 6u + k] = fake_net_mac[k];
    }
    fake_rx_ring[slot].ctrl = SLEEP_NET_RX_WHOLE | (14u + WOL_PACKET_BYTES);
    fake_rx_ring[slot].addr |= SLEEP_NET_RX_USED;
}

static void check_ring_rearmed(uint32_t start, uint32_t count) {
    for (uint32_t k = 0u; k < count; ++k) {
        const uint32_t i = (start + k) % FAKE_NET_RING_LEN;
        CHECK(fake_rx_ring[i].addr == fake_rx_snap[i].addr, "rx addr not rearmed", i);
        CHECK(fake_rx_ring[i].ctrl == 0u, "rx ctrl not cleared", i);
        CHECK(fake_rx_ring[i].addrh == fake_rx_snap[i].addrh, "rx addrh mutated", i);
        CHECK(fake_rx_ring[i].resvd == 0u, "rx resvd mutated", i);
    }
}

static void run_sleep_phase2(uint64_t context) {
    check_reset_state(context, CONTEXT + 2);
    CHECK(fake_hw.wdog_cnt == 0u, "unarmed wdog touched", fake_hw.wdog_cnt);
    const uint32_t wake_bit = 1u << (WAKE_LINE % 32);
    CHECK((GICD[0x100 / 4 + WAKE_LINE / 32] & wake_bit) == 0u, "wake enable touched", 0);

    struct hvc_res info = hvc(MALUM_HVC_WAKE_INFO, 0, 0, 0);
    CHECK(info.x0 == SLEEP_REASON_INTERRUPT, "reason irq", info.x0);
    CHECK(info.x1 == WAKE_LINE, "intid irq", info.x1);
    CHECK(info.x2 == 2ULL, "count 2", info.x2);

    GICD[0x280 / 4 + WAKE_LINE / 32] = wake_bit;
    __asm__ volatile("dsb sy" ::: "memory");

    /* WAKE_NET parameter validation: reject unaligned ring, zero len, multicast MAC. */
    const uint64_t ring_pa = (uint64_t)(uintptr_t)fake_rx_ring;
    const uint64_t ring_cfg = sleep_net_pack_cfg(FAKE_NET_RING_LEN, FAKE_NET_RBOF);
    const uint64_t mac_u64 = sleep_net_pack_mac(fake_net_mac);
    CHECK(hvc5(MALUM_HVC_WAKE_NET, ring_pa + 4ULL, ring_cfg, mac_u64, FAKE_NET_DMA_MASK).x0 == (uint64_t)-2LL,
          "wake_net unaligned", 0);
    CHECK(hvc5(MALUM_HVC_WAKE_NET, ring_pa, 0ULL, mac_u64, FAKE_NET_DMA_MASK).x0 == (uint64_t)-2LL,
          "wake_net zero len", 0);
    CHECK(hvc5(MALUM_HVC_WAKE_NET, ring_pa, ring_cfg, mac_u64 | 1ULL, FAKE_NET_DMA_MASK).x0 == (uint64_t)-2LL,
          "wake_net mcast mac", 0);

    /* Round 1: 15 non-matching frames starting at slot 10 wrapping through 15 -> 8 (slot 9 free). */
    init_fake_net_ring();
    for (uint32_t k = 0u; k < FAKE_NET_RING_LEN - 1u; ++k) {
        put_non_magic((10u + k) % FAKE_NET_RING_LEN, (uint8_t)k);
    }
    __asm__ volatile("dsb sy" ::: "memory");
    CHECK(hvc5(MALUM_HVC_WAKE_NET, ring_pa, ring_cfg, mac_u64, FAKE_NET_DMA_MASK).x0 == 0ULL,
          "wake_net arm 1", 0);
    CHECK(hvc(MALUM_HVC_WAKE_AT, now() + freq() / 50ULL, 0, 0).x0 == 0ULL, "wake_at 3", 0);
    suspend_phase = 3u;
    hvc(PSCI_SYSTEM_SUSPEND64, (uint64_t)(uintptr_t)payload_start, CONTEXT + 3, 0);
    fail("suspend 3 returned", 0);
}

static void run_sleep_phase3(uint64_t context) {
    check_reset_state(context, CONTEXT + 3);
    struct hvc_res info = hvc(MALUM_HVC_WAKE_INFO, 0, 0, 0);
    CHECK(info.x0 == SLEEP_REASON_TIME, "reason time 3", info.x0);
    CHECK(info.x2 == 3ULL, "count 3", info.x2);
    check_ring_rearmed(0u, FAKE_NET_RING_LEN);

    /* Round 2: all 16 slots filled with non-matching frames (total 31 so far). */
    for (uint32_t i = 0u; i < FAKE_NET_RING_LEN; ++i)
        put_non_magic(i, (uint8_t)(0x20u + i));
    __asm__ volatile("dsb sy" ::: "memory");
    const uint64_t ring_pa = (uint64_t)(uintptr_t)fake_rx_ring;
    const uint64_t ring_cfg = sleep_net_pack_cfg(FAKE_NET_RING_LEN, FAKE_NET_RBOF);
    const uint64_t mac_u64 = sleep_net_pack_mac(fake_net_mac);
    CHECK(hvc5(MALUM_HVC_WAKE_NET, ring_pa, ring_cfg, mac_u64, FAKE_NET_DMA_MASK).x0 == 0ULL,
          "wake_net arm 2", 0);
    CHECK(hvc(MALUM_HVC_WAKE_AT, now() + freq() / 50ULL, 0, 0).x0 == 0ULL, "wake_at 4", 0);
    suspend_phase = 4u;
    hvc(PSCI_SYSTEM_SUSPEND64, (uint64_t)(uintptr_t)payload_start, CONTEXT + 4, 0);
    fail("suspend 4 returned", 0);
}

static void run_sleep_phase4(uint64_t context) {
    check_reset_state(context, CONTEXT + 4);
    struct hvc_res info = hvc(MALUM_HVC_WAKE_INFO, 0, 0, 0);
    CHECK(info.x0 == SLEEP_REASON_TIME, "reason time 4", info.x0);
    CHECK(info.x2 == 4ULL, "count 4", info.x2);
    check_ring_rearmed(0u, FAKE_NET_RING_LEN);

    /* Round 3: 5 more non-matching frames (36 total > 2x ring size 32) at slots 5..9, then magic at 10. */
    for (uint32_t k = 0u; k < 5u; ++k)
        put_non_magic(5u + k, (uint8_t)(0x40u + k));
    put_magic(10u);
    __asm__ volatile("dsb sy" ::: "memory");
    const uint64_t ring_pa = (uint64_t)(uintptr_t)fake_rx_ring;
    const uint64_t ring_cfg = sleep_net_pack_cfg(FAKE_NET_RING_LEN, FAKE_NET_RBOF);
    const uint64_t mac_u64 = sleep_net_pack_mac(fake_net_mac);
    CHECK(hvc5(MALUM_HVC_WAKE_NET, ring_pa, ring_cfg, mac_u64, FAKE_NET_DMA_MASK).x0 == 0ULL,
          "wake_net arm 3", 0);
    suspend_phase = 5u;
    hvc(PSCI_SYSTEM_SUSPEND64, (uint64_t)(uintptr_t)payload_start, CONTEXT + 5, 0);
    fail("suspend 5 returned", 0);
}

static void run_sleep_phase5(uint64_t context) {
    check_reset_state(context, CONTEXT + 5);
    struct hvc_res info = hvc(MALUM_HVC_WAKE_INFO, 0, 0, 0);
    CHECK(info.x0 == SLEEP_REASON_NETWORK, "reason net", info.x0);
    CHECK(info.x1 == 0ULL, "intid net", info.x1);
    CHECK(info.x2 == 5ULL, "count 5", info.x2);
    check_ring_rearmed(5u, 5u);

    /* WAKE_NET is one-shot: disarming succeeds and next sleep without re-arming wakes on timer. */
    CHECK(hvc5(MALUM_HVC_WAKE_NET, 0ULL, 0ULL, 0ULL, 0ULL).x0 == 0ULL, "wake_net disarm", 0);
    CHECK(hvc(MALUM_HVC_WAKE_AT, now() + freq() / 50ULL, 0, 0).x0 == 0ULL, "wake_at 6", 0);
    suspend_phase = 6u;
    hvc(PSCI_SYSTEM_SUSPEND64, (uint64_t)(uintptr_t)payload_start, CONTEXT + 6, 0);
    fail("suspend 6 returned", 0);
}

static void run_sleep_phase6(uint64_t context) {
    check_reset_state(context, CONTEXT + 6);
    struct hvc_res info = hvc(MALUM_HVC_WAKE_INFO, 0, 0, 0);
    CHECK(info.x0 == SLEEP_REASON_TIME, "reason time 6", info.x0);
    CHECK(info.x1 == 0ULL, "intid time 6", info.x1);
    CHECK(info.x2 == 6ULL, "count 6", info.x2);

    for (uint64_t c = 1; c < 4; ++c)
        turn_on(c);
    print("\nsleep_qemu: PASS\n");
    hvc(PSCI_SYSTEM_OFF, 0, 0, 0);
    for (;;)
        __asm__ volatile("wfi");
}

void payload_entry(uint64_t core, uint64_t context) {
    if (core != 0ULL) {
        check_reset_state(context, CONTEXT + core);
        ++arrivals[core];
        if (EXPECT_SLEEP) {
            while (stay_on[core])
                __asm__ volatile("yield");
            hvc(PSCI_CPU_OFF, 0, 0, 0);
            fail("cpu_off returned", core);
        } else {
            CHECK(hvc(PSCI_CPU_OFF, 0, 0, 0).x0 == (uint64_t)-1LL, "sec cpu_off off", core);
            done_no_sleep[core] = 1u;
            for (;;)
                __asm__ volatile("wfi");
        }
    }
    if (!EXPECT_SLEEP) run_no_sleep();
    if (suspend_phase == 0u) run_sleep_phase0();
    if (suspend_phase == 1u) run_sleep_phase1(context);
    if (suspend_phase == 2u) run_sleep_phase2(context);
    if (suspend_phase == 3u) run_sleep_phase3(context);
    if (suspend_phase == 4u) run_sleep_phase4(context);
    if (suspend_phase == 5u) run_sleep_phase5(context);
    run_sleep_phase6(context);
}

__asm__(".section .payload, \"ax\"\n"
        ".global payload_start\n"
        "payload_start:\n"
        " mov x19, x0\n"
        " mrs x20, mpidr_el1\n"
        " and x20, x20, #0xff\n"
        " ldr x1, =payload_stacks\n"
        " add x2, x20, #1\n"
        " add x1, x1, x2, lsl #14\n"
        " mov sp, x1\n"
        " mov x0, x20\n"
        " mov x1, x19\n"
        " bl payload_entry\n"
        "1: wfi\n"
        " b 1b\n"
        ".ltorg\n"
        ".section .payload_bss, \"aw\", %nobits\n"
        ".balign 16\n"
        "payload_stacks: .skip 65536\n"
        ".text\n");
