#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

/* A pretend firmware mailbox and fan: every register access of malum_sleep_power.h lands here. */
#define SLEEP_POWER_IO
static uint32_t sleep_rd32(uint64_t pa);
static void sleep_wr32(uint64_t pa, uint32_t v);
static void sleep_barrier(void) {}

#include "malum_sleep_power.h"

static struct {
    uint32_t buf[64], fan[32], rate[16], min[16], temp;
    uint32_t queue[4], queued, sets, updates;
    int mute, full, stale, wrong_id;
    uint64_t clock;
} fw;

static uint64_t fake_now(void) {
    return fw.clock += 10u;
}

static void answer(void) {
    if (fw.mute) return;
    if (fw.stale) fw.queue[fw.queued++] = 0x06000008u; /* reply to somebody else's call */
    const uint32_t tag = fw.buf[2], id = fw.buf[5];
    assert(fw.buf[0] == 24u + fw.buf[3] && fw.buf[1] == 0u && fw.buf[(fw.buf[0] / 4u) - 1u] == 0u);
    uint32_t v = 0u;
    if (tag == SLEEP_TAG_GET_TEMP)
        v = fw.temp;
    else if (tag == SLEEP_TAG_GET_RATE)
        v = fw.rate[id];
    else if (tag == SLEEP_TAG_GET_MIN)
        v = fw.min[id];
    else if (tag == SLEEP_TAG_SET_RATE) {
        assert(fw.buf[3] == 12u);
        v = fw.rate[id] = fw.buf[6] < fw.min[id] ? fw.min[id] : fw.buf[6];
        fw.sets++;
    } else
        assert(!"unknown tag");
    fw.buf[6] = v;
    if (fw.wrong_id) fw.buf[5] = id + 1u;
    fw.buf[1] = 0x80000000u;
    fw.buf[4] = 0x80000008u;
    fw.queue[fw.queued++] = (uint32_t)SLEEP_MBOX_BUF_PA | 8u;
}

static uint32_t sleep_rd32(uint64_t pa) {
    if (pa == SLEEP_MBOX_PA + SLEEP_MBOX_STATUS)
        return (fw.full ? SLEEP_MBOX_FULL : 0u) | (fw.queued ? 0u : SLEEP_MBOX_EMPTY);
    if (pa == SLEEP_MBOX_PA) {
        assert(fw.queued);
        const uint32_t v = fw.queue[0];
        memmove(fw.queue, fw.queue + 1, sizeof(fw.queue) - sizeof(fw.queue[0]));
        fw.queued--;
        return v;
    }
    if (pa >= SLEEP_FAN_PWM_PA && pa < SLEEP_FAN_PWM_PA + sizeof(fw.fan))
        return fw.fan[(pa - SLEEP_FAN_PWM_PA) / 4u];
    assert(pa >= SLEEP_MBOX_BUF_PA && pa < SLEEP_MBOX_BUF_PA + sizeof(fw.buf));
    return fw.buf[(pa - SLEEP_MBOX_BUF_PA) / 4u];
}

static void sleep_wr32(uint64_t pa, uint32_t v) {
    if (pa == SLEEP_MBOX_PA + SLEEP_MBOX_WRITE) {
        assert(v == ((uint32_t)SLEEP_MBOX_BUF_PA | 8u));
        answer();
    } else if (pa >= SLEEP_FAN_PWM_PA && pa < SLEEP_FAN_PWM_PA + sizeof(fw.fan)) {
        const uint32_t i = (uint32_t)(pa - SLEEP_FAN_PWM_PA) / 4u;
        assert(i == 0u || i == SLEEP_FAN_DUTY / 4u); /* never the range or another channel */
        fw.updates += i == 0u && (v & SLEEP_FAN_UPDATE) != 0u;
        fw.fan[i] = i == 0u ? v & ~SLEEP_FAN_UPDATE : v;
    } else {
        assert(pa >= SLEEP_MBOX_BUF_PA && pa < SLEEP_MBOX_BUF_PA + sizeof(fw.buf));
        fw.buf[(pa - SLEEP_MBOX_BUF_PA) / 4u] = v;
    }
}

#define HZ 24000000ull
#define DUTY fw.fan[SLEEP_FAN_DUTY / 4u]

static void reset(void) {
    memset(&fw, 0, sizeof(fw));
    fw.rate[SLEEP_CLK_ARM] = 2400000000u;
    fw.min[SLEEP_CLK_ARM] = 1500000000u;
    fw.rate[SLEEP_CLK_V3D] = 960000000u;
    fw.min[SLEEP_CLK_V3D] = 500000000u;
    fw.temp = 45000u;
    fw.fan[0] = 0x9u;
    fw.fan[SLEEP_FAN_RANGE / 4u] = 255u;
    DUTY = 102u;
}

static void step_at(struct sleep_power *p, uint32_t temp) {
    fw.temp = temp;
    fw.clock += 3u * HZ;
    sleep_power_step(p);
}

static void test_down_and_back(void) {
    struct sleep_power p;
    memset(&p, 0xa5, sizeof(p)); /* the stub's stack isn't clean either */
    reset();
    sleep_power_enter(&p, fake_now, HZ);
    assert(fw.rate[SLEEP_CLK_ARM] == 1500000000u && fw.rate[SLEEP_CLK_V3D] == 500000000u);
    assert(p.arm_low_hz == 1500000000u && DUTY == 0u && fw.updates == 1u);
    const uint32_t sets = fw.sets;
    for (int i = 0; i < 5; ++i)
        step_at(&p, 45000u);
    assert(fw.sets == sets && fw.updates == 1u); /* nothing repeated */
    sleep_power_leave(&p);
    assert(fw.rate[SLEEP_CLK_ARM] == 2400000000u && fw.rate[SLEEP_CLK_V3D] == 960000000u);
    assert(DUTY == 102u && fw.fan[0] == 0x9u);
}

static void test_temperature(void) {
    struct sleep_power p;
    reset();
    fw.temp = 60000u; /* warm at the start: the fan keeps its speed until the board is cool */
    sleep_power_enter(&p, fake_now, HZ);
    assert(DUTY == 102u && fw.updates == 0u);
    step_at(&p, 54999u);
    assert(DUTY == 0u);
    step_at(&p, 69999u);
    assert(DUTY == 0u);
    step_at(&p, 70000u);
    assert(DUTY == 255u);
    step_at(&p, 55000u);
    assert(DUTY == 255u);
    step_at(&p, 54000u);
    assert(DUTY == 0u);
    sleep_power_leave(&p);
    assert(DUTY == 102u);

    reset();
    fw.temp = 75000u; /* hot at the start */
    sleep_power_enter(&p, fake_now, HZ);
    assert(DUTY == 255u);
    sleep_power_leave(&p);
    assert(DUTY == 102u);
}

static void test_temperature_lost(void) {
    struct sleep_power p;
    reset();
    sleep_power_enter(&p, fake_now, HZ);
    assert(DUTY == 0u);
    step_at(&p, 0u);
    step_at(&p, 0u);
    assert(DUTY == 0u);
    step_at(&p, 45000u); /* one good reading starts the count again */
    step_at(&p, 0u);
    step_at(&p, 0u);
    assert(DUTY == 0u);
    step_at(&p, 0u);
    assert(DUTY == 255u);
    step_at(&p, 45000u);
    assert(DUTY == 255u); /* stays on for the rest of this sleep */
    sleep_power_leave(&p);
    assert(DUTY == 102u);
}

static void test_no_firmware(void) {
    struct sleep_power p;
    for (int k = 0; k < 3; ++k) {
        reset();
        fw.mute = k == 0;
        fw.full = k == 1;
        fw.wrong_id = k == 2;
        sleep_power_enter(&p, fake_now, HZ);
        assert(fw.clock < HZ); /* gives up quickly */
        step_at(&p, 45000u);
        sleep_power_leave(&p);
        assert(fw.sets == 0u && fw.updates == 0u && DUTY == 102u);
    }
    reset(); /* firmware gone in the middle: waking up still ends, and the fan comes back */
    sleep_power_enter(&p, fake_now, HZ);
    fw.mute = 1;
    const uint64_t begin = fw.clock;
    sleep_power_leave(&p);
    assert(fw.clock - begin < 2u * HZ && DUTY == 102u);
}

static void test_odd_boards(void) {
    struct sleep_power p;
    reset(); /* force_turbo=1: minimum = maximum */
    fw.min[SLEEP_CLK_ARM] = fw.rate[SLEEP_CLK_ARM];
    fw.min[SLEEP_CLK_V3D] = fw.rate[SLEEP_CLK_V3D];
    sleep_power_enter(&p, fake_now, HZ);
    assert(fw.sets == 0u && DUTY == 0u);
    sleep_power_leave(&p);
    assert(fw.sets == 0u && DUTY == 102u);

    const uint32_t ranges[2] = {0u, 0xffffffffu}; /* PWM never set up, or RP1 not answering */
    for (int k = 0; k < 2; ++k) {
        reset();
        fw.fan[SLEEP_FAN_RANGE / 4u] = ranges[k];
        DUTY = ranges[k];
        sleep_power_enter(&p, fake_now, HZ);
        step_at(&p, 80000u);
        for (int i = 0; i < 4; ++i)
            step_at(&p, 0u);
        sleep_power_leave(&p);
        assert(fw.updates == 0u && fw.rate[SLEEP_CLK_ARM] == 2400000000u);
    }

    reset(); /* the kext's last call was still being answered when it was parked */
    fw.stale = 1;
    sleep_power_enter(&p, fake_now, HZ);
    assert(fw.rate[SLEEP_CLK_ARM] == 1500000000u && DUTY == 0u);
    sleep_power_leave(&p);
    assert(fw.rate[SLEEP_CLK_ARM] == 2400000000u && DUTY == 102u);
}

int main(void) {
    test_down_and_back();
    test_temperature();
    test_temperature_lost();
    test_no_firmware();
    test_odd_boards();
    printf("sleep_power_host: PASS\n");
    return 0;
}
