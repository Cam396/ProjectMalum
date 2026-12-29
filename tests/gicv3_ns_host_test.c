/* SPDX-License-Identifier: MIT
 * Host unit tests for core/kernel/gicv3_ns_dispatch.h (always-active checks under Debug & Release).
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "gicv3_ns_dispatch.h"

#define CHECK(cond)                                                                                          \
    do {                                                                                                     \
        if (!(cond)) {                                                                                       \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond);                                  \
            exit(1);                                                                                         \
        }                                                                                                    \
    } while (0)

typedef struct {
    uint32_t hppir1;
    uint32_t iar1;
    int iar_reads;
    int eoir_writes;
    uint32_t last_eoir;
    int vtimer_calls;
    uint32_t last_vtimer_iar;
    int repend_calls;
    uint32_t last_repend;
    int crumb_calls;
    uint64_t last_crumb_id;
    uint64_t last_crumb_a0;
    uint64_t last_crumb_a1;
} mock_gic_t;

static uint32_t m_hppir1(void *ctx) {
    return ((mock_gic_t *)ctx)->hppir1;
}
static uint32_t m_iar1(void *ctx) {
    mock_gic_t *m = (mock_gic_t *)ctx;
    m->iar_reads++;
    return m->iar1;
}
static void m_eoir1(void *ctx, uint32_t iar) {
    mock_gic_t *m = (mock_gic_t *)ctx;
    m->eoir_writes++;
    m->last_eoir = iar;
}
static void m_vtimer(void *ctx, uint32_t iar) {
    mock_gic_t *m = (mock_gic_t *)ctx;
    m->vtimer_calls++;
    m->last_vtimer_iar = iar;
}
static void m_repend(void *ctx, uint32_t intid) {
    mock_gic_t *m = (mock_gic_t *)ctx;
    m->repend_calls++;
    m->last_repend = intid;
}
static void m_crumb(void *ctx, uint64_t id, uint64_t a0, uint64_t a1) {
    mock_gic_t *m = (mock_gic_t *)ctx;
    m->crumb_calls++;
    m->last_crumb_id = id;
    m->last_crumb_a0 = a0;
    m->last_crumb_a1 = a1;
}

int main(void) {
    const gicv3_ns_ops_t ops = {m_hppir1, m_iar1, m_eoir1, m_vtimer, m_repend, m_crumb};
    const uint64_t kIc = 0xfffffe0012345678ULL;

    /* 1. GICD_CTLR.DS bit classification */
    CHECK(gicv3_is_ns_gicd(0x00000037u) == 1);
    CHECK(gicv3_is_ns_gicd(0x00000077u) == 0); /* bit 6 (DS) set */

    /* 2. ic != 0 && non-vtimer HPPIR1: forward to AppleARMGICv3 without reading IAR1 */
    {
        mock_gic_t m = {.hppir1 = 64u, .iar1 = 64u};
        CHECK(gicv3_ns_sleh_irq_dispatch(kIc, &ops, &m) == kIc);
        CHECK(m.iar_reads == 0 && m.eoir_writes == 0 && m.vtimer_calls == 0);
    }

    /* 3. vtimer (PPI 27): ack, handle, EOI, return 0 */
    {
        mock_gic_t m = {.hppir1 = 27u, .iar1 = 27u};
        CHECK(gicv3_ns_sleh_irq_dispatch(kIc, &ops, &m) == 0ULL);
        CHECK(m.iar_reads == 1 && m.vtimer_calls == 1 && m.eoir_writes == 1 && m.last_eoir == 27u);
    }

    /* 4. Spurious INTID (>= 1020): never EOI */
    {
        mock_gic_t m = {.hppir1 = 27u, .iar1 = 1023u};
        CHECK(gicv3_ns_sleh_irq_dispatch(kIc, &ops, &m) == 0ULL);
        CHECK(m.iar_reads == 1 && m.eoir_writes == 0 && m.vtimer_calls == 0 && m.repend_calls == 0);
    }

    /* 5. HPPIR1/IAR1 race (hppir == 27, acked SPI 88 with ic != 0): EOI + repend + crumb 0x6202 + return ic */
    {
        mock_gic_t m = {.hppir1 = 27u, .iar1 = 88u};
        CHECK(gicv3_ns_sleh_irq_dispatch(kIc, &ops, &m) == kIc);
        CHECK(m.eoir_writes == 1 && m.last_eoir == 88u);
        CHECK(m.repend_calls == 1 && m.last_repend == 88u);
        CHECK(m.crumb_calls == 1 && m.last_crumb_id == GICV3_CRUMB_RACE_REPEND);
    }

    /* 6. Early pre-IOKit (ic == 0) non-timer IRQ: EOI + crumb 0x6200 + return 0 */
    {
        mock_gic_t m = {.hppir1 = 42u, .iar1 = 42u};
        CHECK(gicv3_ns_sleh_irq_dispatch(0ULL, &ops, &m) == 0ULL);
        CHECK(m.eoir_writes == 1 && m.last_eoir == 42u && m.repend_calls == 0);
        CHECK(m.crumb_calls == 1 && m.last_crumb_id == GICV3_CRUMB_EARLY_OTHER);
    }

    return 0;
}
