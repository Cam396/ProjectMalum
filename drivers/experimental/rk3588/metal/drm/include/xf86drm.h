/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Minimal libdrm header for building Mesa's Gallium Panfrost (Panthor kmod) natively on macOS.
 * Matches the subset of libdrm functions implemented by malum_drm_mali.c. */
#pragma once

#include <stddef.h>
#include <stdint.h>

#include "drm-uapi/drm.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Open the RK3588 Mali GPU device and return a stand-in DRM file descriptor, or -1 with errno. */
int malum_drm_open(void);
/* Attach to an existing IOKit connection (e.g. MalumV3DMTLDevice's gDev.conn) and return a DRM fd. */
int malum_drm_open_conn(uint32_t conn);
/* Configure owner PID for IOSurface imports through drmPrimeFDToHandle(). */
void malum_drm_surface_owner(uint32_t pid);
/* Size in bytes of an imported IOSurface / user-memory BO handle. */
uint64_t malum_drm_surface_size(uint32_t handle);
/* Current process GPU memory tracking (bytes). */
uint64_t malum_drm_allocated(void);
uint64_t malum_drm_memory(void);
/* Import an IOSurface ID or existing kernel BO handle into Panthor's handle table. */
int malum_drm_import_memory(void *memory, size_t size, int read_only);
uint32_t malum_drm_memory_handle(int number);
/* Register an existing Metal-owned kernel BO handle (from MALUM_CREATE_BUFFER / MALUM_IMPORT_SURFACE)
 * as a zero-copy PRIME token for Gallium screen->resource_from_handle(). Returns a PRIME token >= 0x40000000
 * or -1 on error. Releasing via drmCloseBufferHandle() drops only the DRM alias, never the kernel BO. */
int malum_drm_wrap_kernel_bo(uint32_t kernel_handle, uint64_t size_bytes, int cached);
/* Drop a cached kernel BO alias from the lookup table before Metal destroys the kernel BO. */
void malum_drm_forget_kernel_bo(uint32_t kernel_handle);
/* Release an external/FB PRIME token ONLY if Mesa never imported it via drmPrimeFDToHandle(). */
void malum_drm_drop_unimported_token(int prime_token);
/* Privileged PRIME import. Use the acquired plane for rendering. Legacy import snapshots the visible plane. */
int malum_drm_import_fb_plane(uint32_t plane, uint32_t *out_w, uint32_t *out_h, uint32_t *out_stride,
                              uint64_t *out_size);
int malum_drm_import_fb(uint32_t *out_w, uint32_t *out_h, uint32_t *out_stride, uint64_t *out_size);
/* Cache maintenance for cached kernel BOs (0 = CLEAN_FOR_GPU, 1 = INV_FOR_CPU, 2 = CLEAN_INV). */
int malum_drm_bo_sync(uint32_t kernel_handle, uint64_t offset, uint64_t length, uint32_t sync_op);
/* Cross-process IOSurface GPU-write tracking. */
int malum_drm_surface_writing(uint32_t surface, int step);
int malum_drm_surfaces_wait(const uint32_t *surfaces, unsigned count, unsigned timeout_us);
/* Syncobj fault/loss query & lightweight clone. */
/* Check the singleton frontend's last flush. A failed flush cancels queued streams.
 * -ETIMEDOUT means a kernel submission is still outstanding. */
int malum_drm_check_submission(int fence_ok);
/* Accept new submissions after a loss. Call it once the lost group was replaced.
 * -EIO: no group is left, or one is still lost or running. */
int malum_drm_clear_loss(void);
/* A submission was refused or lost, and malum_drm_clear_loss() has not run since. */
int malum_drm_submission_failed(void);
/* Waits until the kernel has run all that is queued now, unmaps included: freed memory is free after it. */
int malum_drm_idle(void);
int malum_drm_syncobj_lost(uint32_t handle);
/* The flip to the picture of a scanout ticket, once the streams `syncobj` stands for have ended and before a later one
 * starts. The kernel's queue does it by itself if there is one, and later streams are queued without a wait. fn is called
 * on another thread or, if the streams have ended already, on this one. 0, or an error without a call. */
enum malum_drm_turn {
    MALUM_DRM_TURN_LOST,     /* a stream was lost: no flip */
    MALUM_DRM_TURN_NOW,      /* fn has to flip */
    MALUM_DRM_TURN_ACCEPTED, /* queued for VP0, not necessarily visible yet */
    MALUM_DRM_TURN_REFUSED,  /* stream completed but the flip did not take effect */
};
int malum_drm_flip_after(uint32_t syncobj, uint64_t ticket, uint32_t sid,
                         void (*fn)(void *ctx, enum malum_drm_turn turn), void *ctx);
int malum_drm_syncobj_copy(int fd, uint32_t from, uint32_t *copy);
/* Mesa os_mmap / os_munmap hooks (mesa-patches/0001-panfrost-macos-build.patch). */
void *malum_drm_mmap(void *address, size_t length, int prot, int flags, int fd, long long offset);
int malum_drm_munmap(void *address, size_t length);

typedef struct _drmVersion {
    int version_major, version_minor, version_patchlevel;
    int name_len;
    char *name;
    int date_len;
    char *date;
    int desc_len;
    char *desc;
} drmVersion, *drmVersionPtr;

drmVersionPtr drmGetVersion(int fd);
void drmFreeVersion(drmVersionPtr version);
int drmGetCap(int fd, uint64_t capability, uint64_t *value);
int drmIoctl(int fd, unsigned long request, void *arg);
int drmCloseBufferHandle(int fd, uint32_t handle);
int drmPrimeHandleToFD(int fd, uint32_t handle, uint32_t flags, int *prime_fd);
int drmPrimeFDToHandle(int fd, int prime_fd, uint32_t *handle);

int drmSyncobjCreate(int fd, uint32_t flags, uint32_t *handle);
int drmSyncobjDestroy(int fd, uint32_t handle);
int drmSyncobjHandleToFD(int fd, uint32_t handle, int *obj_fd);
int drmSyncobjFDToHandle(int fd, int obj_fd, uint32_t *handle);
int drmSyncobjImportSyncFile(int fd, uint32_t handle, int sync_file_fd);
int drmSyncobjExportSyncFile(int fd, uint32_t handle, int *sync_file_fd);
int drmSyncobjWait(int fd, uint32_t *handles, unsigned num_handles, int64_t timeout_nsec, unsigned flags,
                   uint32_t *first_signaled);
int drmSyncobjReset(int fd, const uint32_t *handles, uint32_t handle_count);
int drmSyncobjSignal(int fd, const uint32_t *handles, uint32_t handle_count);
int drmSyncobjTimelineWait(int fd, uint32_t *handles, uint64_t *points, unsigned num_handles,
                           int64_t timeout_nsec, unsigned flags, uint32_t *first_signaled);
int drmSyncobjTimelineSignal(int fd, const uint32_t *handles, uint64_t *points, uint32_t handle_count);
int drmSyncobjQuery(int fd, uint32_t *handles, uint64_t *points, uint32_t handle_count);
int drmSyncobjQuery2(int fd, uint32_t *handles, uint64_t *points, uint32_t handle_count, uint32_t flags);
int drmSyncobjTransfer(int fd, uint32_t dst_handle, uint64_t dst_point, uint32_t src_handle,
                       uint64_t src_point, uint32_t flags);

#ifdef __cplusplus
}
#endif
