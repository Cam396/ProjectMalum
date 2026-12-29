/* SPDX-License-Identifier: MIT */
/* Pure sleep and wake logic for the Pi 5 EL2 stub (malum_el2.c), host-testable.
 *
 * Line-set and SGI-drop shape ported from Pectin 759391f88 (github.com/Cosmo/pectin, MIT,
 * Copyright (c) 2026 pectin contributors). Unlike Pectin, this stub never alters GIC enable bits,
 * polls the BCM2712 power button GPIO directly, keeps the hardware watchdog armed, supports a
 * CNTPCT_EL0 wake deadline, and renames sleep-disabled in the Apple DeviceTree on request. */
#ifndef MALUM_SLEEP_H
#define MALUM_SLEEP_H

#include <stdint.h>

#define PSCI_CPU_OFF          0x84000002ULL
#define PSCI_SYSTEM_SUSPEND64 0xc400000eULL
#define PSCI_DENIED           ((uint64_t)-3LL)
#define PSCI_ALREADY_ON       ((uint64_t)-4LL)

#define MALUM_HVC_SLEEP_ENABLE 0x77770030ULL
#define MALUM_HVC_WAKE_SPI     0x77770031ULL
#define MALUM_HVC_WAKE_AT      0x77770032ULL
#define MALUM_HVC_WAKE_INFO    0x77770033ULL
#define MALUM_HVC_SLEEP_KIND   0x77770034ULL

enum {
    SLEEP_KIND_NONE  = 0u,
    SLEEP_KIND_LIGHT = 1u,
    SLEEP_KIND_DEEP  = 2u,
};

enum {
    SLEEP_REASON_NEVER     = 0u,
    SLEEP_REASON_BUTTON    = 1u,
    SLEEP_REASON_INTERRUPT = 2u,
    SLEEP_REASON_TIME      = 3u,
    SLEEP_REASON_NETWORK   = 4u,
};

enum {
    SLEEP_SPI_FIRST      = 32u,
    SLEEP_SPI_LIMIT      = 512u,
    SLEEP_SPI_WORDS      = SLEEP_SPI_LIMIT / 32u,
    SLEEP_GICD_ISPENDR   = 0x200u / 4u,
    SLEEP_GICD_CPENDSGIR = 0xf10u / 4u,
};

#ifndef SLEEP_GPIO_DATA_PA
#define SLEEP_GPIO_DATA_PA 0x107d508504ULL /* BCM2712 GIO bank 0 DATA (0x107d508500 + 0x04) */
#endif
#ifndef SLEEP_GPIO_PWR_BIT
#define SLEEP_GPIO_PWR_BIT (1u << 20) /* PWR_GPIO, active low */
#endif
#ifndef SLEEP_WDOG_RSTC_PA
#define SLEEP_WDOG_RSTC_PA 0x107d20001cULL /* BCM2712 PM_RSTC */
#endif
#ifndef SLEEP_WDOG_PA
#define SLEEP_WDOG_PA 0x107d200024ULL /* BCM2712 PM_WDOG */
#endif

#define SLEEP_WDOG_ACTION_MASK 0x30u
#define SLEEP_WDOG_FULL_RESET  0x20u

/* Single policy point for how the stub waits; a deeper kind can be added here later. */
static inline uint32_t sleep_choose_kind(int sleep_enabled) {
    return sleep_enabled ? SLEEP_KIND_LIGHT : SLEEP_KIND_NONE;
}

static inline int64_t sleep_spi_set(uint32_t *words, uint64_t intid, int on) {
    if (intid < SLEEP_SPI_FIRST || intid >= SLEEP_SPI_LIMIT) return -2;
    const uint32_t idx = (uint32_t)(intid / 32u);
    const uint32_t bit = 1u << (uint32_t)(intid % 32u);
    if (on) {
        words[idx] |= bit;
    } else {
        words[idx] &= ~bit;
    }
    return 0;
}

/* Drop pending software interrupts banked for this CPU. */
static inline void sleep_drop_sgis(volatile uint32_t *gicd) {
    for (uint32_t i = 0; i < 4u; ++i) {
        gicd[SLEEP_GICD_CPENDSGIR + i] = 0xffffffffu;
    }
}

/* Read GICD_ISPENDR only; never touch GIC enable bits. Returns lowest pending wake SPI, or 0. */
static inline uint32_t sleep_wake_spi(const volatile uint32_t *gicd, const uint32_t *wake) {
    for (uint32_t i = 1u; i < SLEEP_SPI_WORDS; ++i) {
        const uint32_t pending = gicd[SLEEP_GICD_ISPENDR + i] & wake[i];
        if (pending != 0u) {
            return i * 32u + (uint32_t)__builtin_ctz(pending);
        }
    }
    return 0u;
}

static inline int sleep_wdog_is_armed(uint32_t rstc) {
    return (rstc & SLEEP_WDOG_ACTION_MASK) == SLEEP_WDOG_FULL_RESET;
}

static inline int sleep_button_pressed(uint32_t gpio_data) {
    return (gpio_data & SLEEP_GPIO_PWR_BIT) == 0u;
}

/* Power-button wake filter: must first be seen released for 50 ms (in case it is still held from
 * starting the sleep), then pressed continuously for 20 ms. */
struct sleep_button {
    uint64_t since;
    uint8_t have_sample;
    uint8_t state_pressed;
    uint8_t armed;
};

static inline void sleep_button_init(struct sleep_button *b) {
    b->since = 0ULL;
    b->have_sample = 0u;
    b->state_pressed = 0u;
    b->armed = 0u;
}

static inline int sleep_button_step(struct sleep_button *b, int pressed, uint64_t now, uint64_t hz) {
    const uint8_t p = pressed ? 1u : 0u;
    if (hz == 0ULL) return 0;
    if (!b->have_sample || p != b->state_pressed) {
        b->have_sample = 1u;
        b->state_pressed = p;
        b->since = now;
        return 0;
    }
    if (now < b->since) {
        b->since = now;
        return 0;
    }
    const uint64_t elapsed = now - b->since;
    if (!b->armed) {
        if (!p && elapsed >= hz / 20ULL) { /* 50 ms released */
            b->armed = 1u;
        }
        return 0;
    }
    return (p && elapsed >= hz / 50ULL) ? 1 : 0; /* 20 ms pressed */
}

static inline int sleep_deadline_reached(uint64_t wake_at, uint64_t now) {
    return wake_at != 0ULL && now >= wake_at;
}

/* Translate boot_args.deviceTreeP (virtual) to physical RAM and bounds-check the span. */
static inline int sleep_dt_phys_addr(uint64_t virt_base, uint64_t phys_base, uint64_t dt_va,
                                     uint32_t dt_len, uint64_t ram_start, uint64_t ram_end,
                                     uint64_t *dt_pa_out) {
    if (dt_len < 8u || dt_len > (16u << 20)) return 0;
    if (dt_va < virt_base) return 0;
    const uint64_t off = dt_va - virt_base;
    if (off > UINT64_MAX - phys_base) return 0;
    const uint64_t pa = phys_base + off;
    if (pa < ram_start || pa >= ram_end || (uint64_t)dt_len > ram_end - pa) return 0;
    *dt_pa_out = pa;
    return 1;
}

enum {
    SLEEP_DT_NOT_FOUND = -1,
    SLEEP_DT_ALREADY   = 0,
    SLEEP_DT_RENAMED   = 1,
    SLEEP_DT_NAME_LEN  = 32u,
    SLEEP_DT_MAX_DEPTH = 64u,
};

static inline uint32_t sleep_rd_le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline int sleep_name_eq(const uint8_t *field, const char *target) {
    uint32_t i = 0u;
    for (; i < SLEEP_DT_NAME_LEN && target[i] != '\0'; ++i) {
        if (field[i] != (uint8_t)target[i]) return 0;
    }
    return target[i] == '\0' && (i == SLEEP_DT_NAME_LEN || field[i] == 0u);
}

static inline void sleep_write_name(uint8_t *field, const char *src) {
    uint32_t i = 0u;
    for (; i < SLEEP_DT_NAME_LEN && src[i] != '\0'; ++i) {
        field[i] = (uint8_t)src[i];
    }
    for (; i < SLEEP_DT_NAME_LEN; ++i) {
        field[i] = 0u;
    }
}

/* Walk an Apple flattened DeviceTree (u32 nprops, u32 nchildren, props[name[32], u32 len, pad4]).
 * Pass 0 validates the whole tree without mutating; pass 1 renames "sleep-disabled" to
 * "sleep-disabled~" (NUL-padded to 32 bytes). Returns SLEEP_DT_RENAMED, SLEEP_DT_ALREADY, or
 * SLEEP_DT_NOT_FOUND (also on malformed input). */
static inline int sleep_dt_rename_disabled(uint8_t *dt, uint32_t dt_len) {
    if (!dt || dt_len < 8u) return SLEEP_DT_NOT_FOUND;
    int found_old = 0, found_new = 0;
    for (int pass = 0; pass < 2; ++pass) {
        uint32_t rem[SLEEP_DT_MAX_DEPTH];
        uint32_t sp = 1u;
        rem[0] = 1u;
        uint32_t pos = 0u;
        while (sp > 0u) {
            if (--rem[sp - 1u] == 0u) --sp;
            if (dt_len - pos < 8u) return SLEEP_DT_NOT_FOUND;
            const uint32_t nprops = sleep_rd_le32(dt + pos);
            const uint32_t nchildren = sleep_rd_le32(dt + pos + 4u);
            pos += 8u;
            for (uint32_t p = 0u; p < nprops; ++p) {
                if (dt_len - pos < SLEEP_DT_NAME_LEN + 4u) return SLEEP_DT_NOT_FOUND;
                uint8_t *name = dt + pos;
                const uint32_t raw_len = sleep_rd_le32(dt + pos + SLEEP_DT_NAME_LEN);
                pos += SLEEP_DT_NAME_LEN + 4u;
                const uint32_t len = raw_len & 0x7fffffffu;
                if (len > dt_len - pos) return SLEEP_DT_NOT_FOUND;
                const uint32_t padded = (len + 3u) & ~3u;
                if (padded < len || padded > dt_len - pos) return SLEEP_DT_NOT_FOUND;
                if (pass == 0) {
                    if (sleep_name_eq(name, "sleep-disabled")) found_old = 1;
                    else if (sleep_name_eq(name, "sleep-disabled~")) found_new = 1;
                } else if (sleep_name_eq(name, "sleep-disabled")) {
                    sleep_write_name(name, "sleep-disabled~");
                }
                pos += padded;
            }
            if (nchildren > 0u) {
                if (sp >= SLEEP_DT_MAX_DEPTH) return SLEEP_DT_NOT_FOUND;
                rem[sp++] = nchildren;
            }
        }
        if (pass == 0) {
            if (!found_old) return found_new ? SLEEP_DT_ALREADY : SLEEP_DT_NOT_FOUND;
        }
    }
    return SLEEP_DT_RENAMED;
}

#endif
