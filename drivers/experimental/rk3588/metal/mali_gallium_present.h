/* SPDX-License-Identifier: MIT */
/* Freestanding-safe entry points from MalumV3DMetal.m into the RK3588 Mali-G610
 * Gallium Panfrost backend for HDMI scanout presentation and hardware clears.
 * Must stay free of system headers beyond <stdint.h> (MalumV3DMetal.m builds -nostdinc).
 */
#ifndef MALUM_MALI_GALLIUM_PRESENT_H
#define MALUM_MALI_GALLIUM_PRESENT_H

#include <stdint.h>

#include "../rk3588_mali_uapi.h"

#ifdef __cplusplus
extern "C" {
#endif

/* conn=0 uses the DRM connection (standalone diagnostic). Acquire returns 0/1 with
 * a ticket, -1 for a single buffer, BUSY for contention or ERROR otherwise. */
enum { MALI_SCANOUT_BUSY = -2, MALI_SCANOUT_ERROR = -3 };
int mali_scanout_acquire(uint32_t conn, uint64_t *ticket);
int mali_scanout_picture(uint32_t conn, uint64_t ticket, uint32_t sid);
int mali_scanout_finish(uint32_t conn, uint64_t ticket, uint32_t action);

/* The newest swap that IOMobileFramebuffer accepted for the desktop's layer. Start with zeros. */
struct mali_swap {
    uint64_t sequence;
    uint32_t surface;
};
/* Waits for a swap other than *swap and stores it: 1. 0: none within the time, -1: the kernel refuses to say. */
int mali_swap_wait(uint32_t conn, struct mali_swap *swap, uint32_t timeout_us);

#define MALI_PICTURE_COMMITS 4u
/* A texture, and where on the display it goes. What is around it becomes black. */
struct mali_picture {
    uint32_t handle, offset, width, height, pitch, pixel_format, surface_id;
    uint8_t gpu_clean;
    uint32_t fit_x, fit_y, fit_w, fit_h;
    const uint32_t *source_failed
        [MALI_PICTURE_COMMITS]; /* atomic flags or NULL: if one is set, don't show a broken frame */
};
int mali_picture_supported(const struct mali_picture *p);

/* Draws the picture into the acquired plane, flips to it if there is a ticket, and returns when that is done:
 * 1. Otherwise: 0 if nothing was drawn because this can't show it (ticket still open for CPU fallback or cancel),
 * -1 if the work was lost (ticket already cancelled if the blit was submitted, otherwise still to be cancelled). */
int mali_gallium_present(uint32_t conn, const struct mali_picture *p, uint32_t plane, uint64_t ticket);

/* A picture and what keeps it alive. */
struct mali_frame {
    struct mali_picture picture;
    void *texture;                       /* its memory */
    void *commits[MALI_PICTURE_COMMITS]; /* owners of picture.source_failed */
    int failed;                          /* a commit whose owner is gone already */
};
struct mali_show {
    int (*find)(uint32_t surface,
                struct mali_frame *frame); /* a surface that nothing was committed to: 0 if unknown */
    int (*copy)(const struct mali_frame *frame,
                int plane);        /* draws with the CPU what the GPU can't: 0 if it can't */
    void (*release)(void *object); /* a texture or a commit */
};

/* A command buffer has drawn into the picture's surface. The newest picture of a surface waits here for its swap, with
 * the commits since the last one. Takes over the references to `texture` and `commit`. `failed`: the commit's flag. */
void mali_picture_commit(const struct mali_picture *p, void *texture, void *commit, const uint32_t *failed,
                         const struct mali_show *with);

/* Shows the picture of `swap`, or of a newer one that comes before a plane is free (`swap` is that one then). Its
 * place in the queue is behind everything committed so far. Returns when the flip is done. For one thread.
 * 1: shown, -1: lost, or the display is busy for too long. */
#define MALI_PICTURE_UNKNOWN 0
int mali_swap_show(uint32_t conn, struct mali_swap *swap, const struct mali_show *with);

#ifdef __cplusplus
}
#endif

#endif
