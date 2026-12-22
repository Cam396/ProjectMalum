/* SPDX-License-Identifier: MIT */
/* rv_overlap.h - how far a command buffer is that -commit did not wait for (rv_overlap_finish). */
#ifndef RV_OVERLAP_H
#define RV_OVERLAP_H

enum {
    RV_OVERLAP_DONE,    /* nothing left, or -commit waited */
    RV_OVERLAP_JOB,     /* committed, its last GPU job still runs */
    RV_OVERLAP_HANDLERS /* the job has run and the status says so; the completed handlers run */
};

static inline void rv_overlap_begin(int *phase) {
    __atomic_store_n(phase, RV_OVERLAP_JOB, __ATOMIC_RELEASE);
}
/* once the job has run and the status is set */
static inline void rv_overlap_complete(int *phase, void (*run_handlers)(void *), void *ctx) {
    __atomic_store_n(phase, RV_OVERLAP_HANDLERS, __ATOMIC_RELEASE);
    run_handlers(ctx);
    __atomic_store_n(phase, RV_OVERLAP_DONE, __ATOMIC_RELEASE);
}
/* -addCompletedHandler: waits for the job only: a handler may add another */
static inline int rv_overlap_job_runs(const int *phase) {
    return __atomic_load_n(phase, __ATOMIC_ACQUIRE) == RV_OVERLAP_JOB;
}
/* -waitUntilCompleted returns after the completed handlers, as Metal's does. 'own_handler': the caller is
 * one of them, and they cannot end before it returns. */
static inline int rv_overlap_waits(const int *phase, int own_handler) {
    const int p = __atomic_load_n(phase, __ATOMIC_ACQUIRE);
    return p == RV_OVERLAP_JOB || (p == RV_OVERLAP_HANDLERS && !own_handler);
}

#endif
