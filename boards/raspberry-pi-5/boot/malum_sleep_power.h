/* SPDX-License-Identifier: MIT */
/* Lower power while light sleep waits (malum_el2.c: core 0, every other core parked, MMU off).
 *
 * The GPU and CPU clocks go to the firmware's own minimum, and the firmware lowers the voltage with them.
 * The fan stops while the board is cool. sleep_power_leave() undoes all of it before macOS runs again, so
 * the kext's clock governor and fan control find what they left. No voltage is ever asked for here.
 *
 * Clocks and temperature go through the firmware's property mailbox (the public mailbox property
 * interface), the fan through RP1's PWM1 channel 3 like fan_pi5.cpp. Nobody else watches the temperature
 * during sleep, so sleep_power_step() does: the fan comes back when the board is warm or can't be read.
 * With force_turbo=1 in config.txt the firmware's minimum is its maximum and the clocks stay up. */
#ifndef MALUM_SLEEP_POWER_H
#define MALUM_SLEEP_POWER_H

#include <stdint.h>

#ifndef SLEEP_MBOX_PA
#define SLEEP_MBOX_PA 0x107c013880ULL
#endif
#ifndef SLEEP_MBOX_BUF_PA
#define SLEEP_MBOX_BUF_PA 0x06010000ULL /* low RAM outside macOS, after the kext's mailbox and GPU pages */
#endif
#ifndef SLEEP_FAN_PWM_PA
#define SLEEP_FAN_PWM_PA 0x1c0009c000ULL /* RP1 BAR1 + 0x9c000 */
#endif

enum {
    SLEEP_MBOX_READ = 0x00u,
    SLEEP_MBOX_STATUS = 0x18u,
    SLEEP_MBOX_WRITE = 0x20u,
    SLEEP_FAN_RANGE = 0x18u + 3u * 16u,
    SLEEP_FAN_DUTY = 0x20u + 3u * 16u,

    SLEEP_CLK_ARM = 3u,
    SLEEP_CLK_V3D = 5u,
    SLEEP_TAG_GET_RATE = 0x00030002u,
    SLEEP_TAG_GET_TEMP = 0x00030006u,
    SLEEP_TAG_GET_MIN = 0x00030007u,
    SLEEP_TAG_SET_RATE = 0x00038002u,

    SLEEP_TEMP_WARM = 70000u, /* millidegrees: fan to full */
    SLEEP_TEMP_COOL = 55000u, /* fan off below this */
    SLEEP_TEMP_TRIES = 3u,    /* unreadable this often in a row: fan to full for the rest of the sleep */
    SLEEP_TEMP_SECONDS = 2u,
};

#define SLEEP_MBOX_FULL 0x80000000u
#define SLEEP_MBOX_EMPTY 0x40000000u
#define SLEEP_FAN_UPDATE (1u << 31)

#ifndef SLEEP_POWER_IO /* the host test brings its own registers */
#define SLEEP_POWER_IO
static inline uint32_t sleep_rd32(uint64_t pa) {
    return *(volatile uint32_t *)(uintptr_t)pa;
}
static inline void sleep_wr32(uint64_t pa, uint32_t v) {
    *(volatile uint32_t *)(uintptr_t)pa = v;
}
static inline void sleep_barrier(void) {
    __asm__ volatile("dsb sy" ::: "memory");
}
#endif

struct sleep_power {
    uint64_t (*now)(void);
    uint64_t hz, next_check;
    uint32_t arm_hz, v3d_hz; /* to go back to, 0 = not changed */
    uint32_t arm_low_hz;
    uint32_t fan_duty, fan_range;
    uint8_t firmware, fan_changed, fan_off, failures;
};

/* One property transaction on the words in the buffer. A late reply to a call the kext made before it was
 * parked is thrown away; the kext then times out and asks again. */
static inline int sleep_mbox_call(const struct sleep_power *p) {
    const uint32_t msg = (uint32_t)SLEEP_MBOX_BUF_PA | 8u;
    const uint64_t begin = p->now(), limit = p->hz / 4ULL;
    while (sleep_rd32(SLEEP_MBOX_PA + SLEEP_MBOX_STATUS) & SLEEP_MBOX_FULL)
        if (p->now() - begin > limit) return 0;
    sleep_barrier();
    sleep_wr32(SLEEP_MBOX_PA + SLEEP_MBOX_WRITE, msg);
    for (;;) {
        if ((sleep_rd32(SLEEP_MBOX_PA + SLEEP_MBOX_STATUS) & SLEEP_MBOX_EMPTY) == 0u &&
            sleep_rd32(SLEEP_MBOX_PA + SLEEP_MBOX_READ) == msg)
            break;
        if (p->now() - begin > limit) return 0;
    }
    sleep_barrier();
    return sleep_rd32(SLEEP_MBOX_BUF_PA + 4ULL) == 0x80000000u &&
           (sleep_rd32(SLEEP_MBOX_BUF_PA + 16ULL) & 0x80000000u) != 0u;
}

/* {id, value} in, {id, value} out. Returns the value, or 0 without a proper answer for this id. */
static inline uint32_t sleep_property(const struct sleep_power *p, uint32_t tag, uint32_t id,
                                      uint32_t value) {
    const uint32_t len = tag == SLEEP_TAG_SET_RATE ? 12u : 8u;
    sleep_wr32(SLEEP_MBOX_BUF_PA + 0ULL, 24u + len);
    sleep_wr32(SLEEP_MBOX_BUF_PA + 4ULL, 0u);
    sleep_wr32(SLEEP_MBOX_BUF_PA + 8ULL, tag);
    sleep_wr32(SLEEP_MBOX_BUF_PA + 12ULL, len);
    sleep_wr32(SLEEP_MBOX_BUF_PA + 16ULL, 0u);
    sleep_wr32(SLEEP_MBOX_BUF_PA + 20ULL, id);
    sleep_wr32(SLEEP_MBOX_BUF_PA + 24ULL, value);
    sleep_wr32(SLEEP_MBOX_BUF_PA + 28ULL, 0u); /* SET_RATE: turbo stays allowed; else the end tag */
    sleep_wr32(SLEEP_MBOX_BUF_PA + 32ULL, 0u);
    if (!sleep_mbox_call(p) || sleep_rd32(SLEEP_MBOX_BUF_PA + 20ULL) != id) return 0u;
    return sleep_rd32(SLEEP_MBOX_BUF_PA + 24ULL);
}

/* Lowers one clock to its minimum. Returns the rate to go back to, or 0 if nothing was changed. */
static inline uint32_t sleep_clock_down(const struct sleep_power *p, uint32_t id, uint32_t *low) {
    const uint32_t rate = sleep_property(p, SLEEP_TAG_GET_RATE, id, 0u);
    const uint32_t min = sleep_property(p, SLEEP_TAG_GET_MIN, id, 0u);
    if (rate == 0u || min == 0u || min >= rate) return 0u;
    *low = sleep_property(p, SLEEP_TAG_SET_RATE, id, min);
    return rate; /* also after a lost answer: the clock may have changed */
}

static inline void sleep_fan_set(struct sleep_power *p, uint32_t duty) {
    sleep_wr32(SLEEP_FAN_PWM_PA + SLEEP_FAN_DUTY, duty);
    sleep_wr32(SLEEP_FAN_PWM_PA, sleep_rd32(SLEEP_FAN_PWM_PA) | SLEEP_FAN_UPDATE);
    p->fan_changed = 1u;
    p->fan_off = duty == 0u;
}

static inline void sleep_power_step(struct sleep_power *p) {
    if (!p->firmware || p->now() < p->next_check) return;
    p->next_check = p->now() + SLEEP_TEMP_SECONDS * p->hz;
    if (p->failures >= SLEEP_TEMP_TRIES) return;
    const uint32_t temp = sleep_property(p, SLEEP_TAG_GET_TEMP, 0u, 0u);
    if (temp == 0u) {
        if (++p->failures == SLEEP_TEMP_TRIES && p->fan_range != 0u) sleep_fan_set(p, p->fan_range);
        return;
    }
    p->failures = 0u;
    if (p->fan_range == 0u) return;
    if (temp >= SLEEP_TEMP_WARM && (p->fan_off || !p->fan_changed))
        sleep_fan_set(p, p->fan_range);
    else if (temp < SLEEP_TEMP_COOL && !p->fan_off)
        sleep_fan_set(p, 0u);
}

static inline void sleep_power_enter(struct sleep_power *p, uint64_t (*now)(void), uint64_t hz) {
    p->now = now;
    p->hz = hz;
    p->next_check = 0ULL;
    p->arm_hz = 0u;
    p->v3d_hz = 0u;
    p->arm_low_hz = 0u;
    p->fan_changed = 0u;
    p->fan_off = 0u;
    p->failures = 0u;
    p->fan_duty = 0u;
    p->fan_range = 0u;
    /* No answer to the first question: leave everything as it is. */
    p->firmware = sleep_property(p, SLEEP_TAG_GET_TEMP, 0u, 0u) != 0u;
    if (!p->firmware) return;
    p->fan_duty = sleep_rd32(SLEEP_FAN_PWM_PA + SLEEP_FAN_DUTY);
    p->fan_range = sleep_rd32(SLEEP_FAN_PWM_PA + SLEEP_FAN_RANGE);
    if (p->fan_range == 0xffffffffu || p->fan_duty > p->fan_range) p->fan_range = 0u; /* not ours: keep off */
    uint32_t v3d_low = 0u;
    p->v3d_hz = sleep_clock_down(p, SLEEP_CLK_V3D, &v3d_low);
    p->arm_hz = sleep_clock_down(p, SLEEP_CLK_ARM, &p->arm_low_hz);
    sleep_power_step(p);
}

static inline void sleep_power_leave(struct sleep_power *p) {
    if (!p->firmware) return;
    /* A second try covers one lost answer; after that the kext's governor sets its own rate anyway. */
    if (p->arm_hz != 0u && sleep_property(p, SLEEP_TAG_SET_RATE, SLEEP_CLK_ARM, p->arm_hz) == 0u)
        (void)sleep_property(p, SLEEP_TAG_SET_RATE, SLEEP_CLK_ARM, p->arm_hz);
    if (p->v3d_hz != 0u && sleep_property(p, SLEEP_TAG_SET_RATE, SLEEP_CLK_V3D, p->v3d_hz) == 0u)
        (void)sleep_property(p, SLEEP_TAG_SET_RATE, SLEEP_CLK_V3D, p->v3d_hz);
    if (p->fan_changed) sleep_fan_set(p, p->fan_duty);
    p->firmware = 0u;
}

#endif
