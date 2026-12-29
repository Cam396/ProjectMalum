/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Internal shared declarations between malum_drm_mali.c and malum_drm_sync.c. */
#pragma once

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include <IOKit/IOKitLib.h>

#include "drm-uapi/panthor_drm.h"
#include "rk3588_mali_uapi.h"
#include "xf86drm.h"

#define MALUM_DRM_MAX_GROUPS 8u
#define MALUM_DRM_GROUP_QUEUE_CAP 256u /* streams and unmaps */

extern pthread_mutex_t g_malum_drm_lock;
extern pthread_cond_t g_malum_drm_sync_cond;
/* A stream, a call, or with neither an unmap of [cs_va, cs_va + unmap_size) that waits its turn. */
struct malum_pending_job {
    void (*call)(void *ctx, enum malum_drm_turn turn);
    void *call_ctx;
    uint64_t cs_va;
    uint64_t unmap_size;
    uint32_t cs_size;
    uint32_t latest_flush;
    uint32_t queue_index;
    uint64_t seqno, fence;
};

struct malum_drm_chain;
unsigned malum_run_streams(uint64_t fifo, struct malum_drm_chain *chain, uint32_t group, uint32_t flags,
                           const struct malum_pending_job *const *jobs, unsigned count);
uint64_t malum_fifo_open(void);
void malum_fifo_close(uint64_t id);
uint64_t malum_fifo_submit(uint64_t id, const MalumMaliStreamSubmit *req);
uint64_t malum_fifo_flip(uint64_t id, uint64_t ticket, uint32_t sid);
/* false: not known to be over. lost: the first fence that failed, or 0. */
bool malum_fifo_wait(uint64_t id, uint64_t fence, uint64_t *lost, bool *accepted);

extern _Atomic int g_submit_failed;
extern io_connect_t g_malum_drm_conn;

/* malum_drm_map.c. `keep` leaves the mapping in place for the next user of a buffer that Mesa owns. */
kern_return_t malum_bo_map(io_connect_t conn, uint32_t handle, uint32_t options, mach_vm_address_t *at,
                           mach_vm_size_t *size);
kern_return_t malum_bo_unmap(io_connect_t conn, uint32_t handle, int keep);
void malum_bo_unmap_unused(io_connect_t conn, uint32_t handle);
/* Its mapping ends with its last user, whoever that is. */
void malum_bo_mark_external(io_connect_t conn, uint32_t handle);
/* malum_bo_unmap() by address. 0: no buffer is mapped there. */
int malum_bo_unmap_at(io_connect_t conn, const void *address, kern_return_t *kr);
/* Writes the CPU's cache lines of a buffer back to memory, a length of 0 meaning all from `offset` on. 0: not mapped here,
 * out of its bounds or too long, and the kernel has to do it. */
int malum_bo_clean(io_connect_t conn, uint32_t handle, uint64_t offset, uint64_t length);

int malum_drm_to_errno(kern_return_t kr);
int malum_drm_set_ret(int ret);

struct malum_drm_job_ref {
    uint32_t group;
    uint32_t generation;
    uint32_t queue;
    uint64_t seqno;
};

struct malum_drm_fence {
    unsigned count;
    int lost;
    struct malum_drm_job_ref job[16];
};

#define MALUM_DRM_READ_ELEM(dst, list, i)                                                                    \
    do {                                                                                                     \
        memset(&(dst), 0, sizeof(dst));                                                                      \
        memcpy(&(dst), (const char *)(uintptr_t)(list).array + (size_t)(i) * (list).stride,                  \
               (list).stride < sizeof(dst) ? (list).stride : sizeof(dst));                                   \
    } while (0)

int malum_drm_do_sync_waits(const struct drm_panthor_obj_array *syncs,
                            const struct malum_drm_job_ref *same_group);
int malum_drm_do_sync_signals(const struct drm_panthor_obj_array *syncs, const struct malum_drm_fence *fence);

/* malum_drm_mali.c: takes the pages at [va, va + size) from the GPU now. */
int malum_drm_unmap(uint64_t va, uint64_t size);
/* Queues an unmap behind the jobs it waits for, so its caller doesn't. 1: it is queued and its signals carry
 * the fence. 0: nothing to wait for, or no room; the caller waits and unmaps. */
int malum_drm_unmap_later(const struct drm_panthor_vm_bind_op *op);

int malum_drm_handle_group_create(struct drm_panthor_group_create *gc);
int malum_drm_handle_group_destroy(uint32_t id);
int malum_drm_handle_group_submit(struct drm_panthor_group_submit *gs);
int malum_drm_handle_group_get_state(struct drm_panthor_group_get_state *st);
