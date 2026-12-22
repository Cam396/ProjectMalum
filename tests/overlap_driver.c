/* SPDX-License-Identifier: MIT */
/* The waits of rv_overlap.h against completed handlers that take a while, add a handler and wait. */
#include <pthread.h>
#include <stdio.h>
#include <unistd.h>

#include "rv_overlap.h"

static int phase, handlers_done, failures;

static void check(int ok, const char *what) {
    if (ok) return;
    ++failures;
    fprintf(stderr, "FAIL %s\n", what);
}

static void handlers(void *ctx) {
    (void)ctx;
    check(!rv_overlap_job_runs(&phase), "a handler that adds a handler would wait for itself");
    check(!rv_overlap_waits(&phase, 1), "a handler that waits for its own command buffer would hang");
    usleep(100000);
    __atomic_store_n(&handlers_done, 1, __ATOMIC_RELEASE);
}

static void *finish(void *arg) {
    (void)arg;
    usleep(20000); /* the GPU job */
    rv_overlap_complete(&phase, handlers, NULL);
    return NULL;
}

int main(void) {
    rv_overlap_begin(&phase);
    check(rv_overlap_job_runs(&phase) && rv_overlap_waits(&phase, 0), "a committed job is not waited for");
    pthread_t t;
    if (pthread_create(&t, NULL, finish, NULL)) return 2;
    while (rv_overlap_waits(&phase, 0)) /* -waitUntilCompleted */
        usleep(100);
    check(__atomic_load_n(&handlers_done, __ATOMIC_ACQUIRE),
          "the wait returned before the completed handlers");
    pthread_join(t, NULL);
    check(!rv_overlap_job_runs(&phase) && !rv_overlap_waits(&phase, 0), "still waiting after the end");
    return failures != 0;
}
