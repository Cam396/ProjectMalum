/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Submission IO for the desktop FIFO and the synchronous v2 compatibility path. */
#include "malum_drm_internal.h"
#include "malum_drm_chain.h"
#include <stdio.h>

/* Whether the kernel ran it. Returns when the GPU is done with it. */
static bool malum_drm_run_stream(uint32_t flags, struct malum_drm_stream stream, uint32_t latest_flush) {
    const MalumMaliStreamSubmit req = {
        .flags = flags,
        .timeout_us = MALUM_MALI_MAX_TIMEOUT_US,
        .cs_gpu_va = stream.va,
        .cs_size = stream.size,
        .latest_flush = latest_flush,
    };
    uint64_t out[2] = {0, 0};
    uint32_t count = 2u;
    const kern_return_t kr = IOConnectCallMethod(g_malum_drm_conn, MALUM_MALI_SUBMIT_STREAM, NULL, 0, &req,
                                                 sizeof(req), out, &count, NULL, NULL);
    if (kr != KERN_SUCCESS)
        fprintf(stderr, "malum_drm_mali: stream submit failed (kr=0x%x va=0x%llx sz=%u)\n", (unsigned)kr,
                (unsigned long long)stream.va, stream.size);
    return kr == KERN_SUCCESS;
}

uint64_t malum_fifo_open(void) {
    uint64_t id = 0;
    uint32_t count = 1;
    const uint64_t feature = MALUM_MALI_FIFO_FLIP;
    kern_return_t rc =
        IOConnectCallScalarMethod(g_malum_drm_conn, MALUM_MALI_FIFO_OPEN, &feature, 1, &id, &count);
    if (rc == kIOReturnBadArgument || rc == kIOReturnUnsupported || rc == kIOReturnNotPrivileged ||
        rc == kIOReturnBusy)
        return 0;
    if (rc || count != 1 || !id) {
        fprintf(stderr, "malum_drm_mali: FIFO open failed (0x%x)\n", (unsigned)rc);
        return 0;
    }
    return id;
}

void malum_fifo_close(uint64_t id) {
    if (id && IOConnectCallScalarMethod(g_malum_drm_conn, MALUM_MALI_FIFO_CLOSE, &id, 1, NULL, NULL))
        fprintf(stderr, "malum_drm_mali: FIFO close failed\n");
}

uint64_t malum_fifo_submit(uint64_t id, const MalumMaliStreamSubmit *req) {
    uint64_t fence = 0;
    uint32_t count = 1;
    kern_return_t rc = IOConnectCallMethod(g_malum_drm_conn, MALUM_MALI_FIFO_SUBMIT, &id, 1, req,
                                           sizeof(*req), &fence, &count, NULL, NULL);
    if (rc || count != 1 || !fence) {
        fprintf(stderr, "malum_drm_mali: FIFO submit failed (0x%x)\n", (unsigned)rc);
        return 0;
    }
    return fence;
}

uint64_t malum_fifo_flip(uint64_t id, uint64_t ticket, uint32_t sid) {
    const uint64_t in[] = {id, ticket, sid};
    uint64_t fence = 0;
    uint32_t count = 1;
    const kern_return_t rc =
        IOConnectCallScalarMethod(g_malum_drm_conn, MALUM_MALI_FIFO_FLIP, in, 3, &fence, &count);
    if (rc || count != 1 || !fence) {
        fprintf(stderr, "malum_drm_mali: FIFO flip failed (0x%x)\n", (unsigned)rc);
        return 0;
    }
    return fence;
}

bool malum_fifo_wait(uint64_t id, uint64_t fence, uint64_t *lost, bool *accepted) {
    const uint64_t in[] = {id, fence};
    uint64_t out[3] = {0};
    const uint32_t expected = accepted ? 3 : 2;
    uint32_t count = expected;
    kern_return_t rc = IOConnectCallScalarMethod(g_malum_drm_conn, MALUM_MALI_FIFO_WAIT, in, 2, out, &count);
    if (rc || count != expected || out[0] < fence || out[1] > out[0]) return false;
    if (accepted) *accepted = out[2] == fence;
    *lost = out[1];
    return true;
}

/* Runs the streams in their order and returns how many of them finished. */
unsigned malum_run_streams(uint64_t fifo, struct malum_drm_chain *chain, uint32_t group, uint32_t flags,
                           const struct malum_pending_job *const *jobs, unsigned count) {
    if (fifo) {
        unsigned sent = count;
        while (sent && !jobs[sent - 1]->fence)
            --sent;
        uint64_t lost = 0;
        if (sent && !malum_fifo_wait(fifo, jobs[sent - 1]->fence, &lost, NULL)) return UINT32_MAX;
        for (unsigned i = 0; i < sent; ++i)
            if (!jobs[i]->fence || (lost && jobs[i]->fence >= lost)) return i;
        return sent;
    }
    if (count > 1u && !chain->handle) (void)malum_drm_chain_open(chain, g_malum_drm_conn, group - 1u);
    if (count > 1u && chain->handle) {
        struct malum_drm_stream streams[MALUM_DRM_CHAIN_MAX];
        for (unsigned i = 0u; i < count; ++i)
            streams[i] = (struct malum_drm_stream){jobs[i]->cs_va, jobs[i]->cs_size};
        const struct malum_drm_stream all = malum_drm_chain_write(chain, streams, count);
        if (malum_drm_run_stream(flags, all, jobs[0]->latest_flush)) return count;
        /* The last one notes its end before the kernel's own work behind it, which may be what failed. */
        const unsigned done = malum_drm_chain_finished(chain, count);
        return done < count ? done : count - 1u;
    }
    for (unsigned i = 0u; i < count; ++i)
        if (!malum_drm_run_stream(flags, (struct malum_drm_stream){jobs[i]->cs_va, jobs[i]->cs_size},
                                  jobs[i]->latest_flush))
            return i;
    return count;
}
