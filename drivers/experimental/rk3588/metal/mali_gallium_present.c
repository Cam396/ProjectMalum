/* SPDX-License-Identifier: MIT */
/* The desktop's picture on the display: a blit into the VOP2 plane that isn't shown (MALUM_MALI_BO_IMPORT_FB),
 * and the flip to it.
 */
#include "mali_gallium_present.h"

#include <string.h>
#include <time.h>

#include "drm-uapi/drm_fourcc.h"
#include "frontend/winsys_handle.h"
#include "mali_gallium_queue.h"
#include "panfrost/pan_fence.h"
#include "util/box.h"
#include "util/u_inlines.h"
#include "xf86drm.h"

static bool ensure_scanout_fb_locked(struct mali_ctx *ctx, uint32_t plane) {
    // Cache successful imports only. A fresh acquisition can recover after memory pressure.
    if (ctx->fb[plane].res) return true;
    uint32_t w = 0u, h = 0u, stride = 0u;
    uint64_t sz = 0u;
    int prime_tok = malum_drm_import_fb_plane(plane, &w, &h, &stride, &sz);
    if (prime_tok < 0) return false;
    if (!w || !h || w > 16384u || h > 16384u || stride < w * 4u || (uint64_t)stride * h > sz) {
        malum_drm_drop_unimported_token(prime_tok);
        return false;
    }

    struct pipe_resource tmpl;
    memset(&tmpl, 0, sizeof(tmpl));
    tmpl.target = PIPE_TEXTURE_2D;
    tmpl.format = PIPE_FORMAT_B8G8R8A8_UNORM;
    tmpl.width0 = w;
    tmpl.height0 = h;
    tmpl.depth0 = 1u;
    tmpl.array_size = 1u;
    tmpl.bind = PIPE_BIND_RENDER_TARGET | PIPE_BIND_SCANOUT | PIPE_BIND_SHARED;

    struct winsys_handle wh;
    memset(&wh, 0, sizeof(wh));
    wh.type = WINSYS_HANDLE_TYPE_FD;
    wh.handle = (unsigned)prime_tok;
    wh.stride = stride;
    wh.offset = 0u;
    wh.modifier = DRM_FORMAT_MOD_LINEAR;

    struct pipe_resource *res = ctx->screen->resource_from_handle(ctx->screen, &tmpl, &wh, 0);
    if (!res) {
        malum_drm_drop_unimported_token(prime_tok);
        return false;
    }
    ctx->fb[plane].width = w;
    ctx->fb[plane].height = h;
    ctx->fb[plane].stride = stride;
    ctx->fb[plane].size = sz;
    ctx->fb[plane].res = res;
    return true;
}

/* The kernel flips only while none of our streams runs. The next picture's may be queued already, so the flip has its
 * place in the queue: right behind the blit. */
struct flip {
    uint32_t conn, sid;
    uint64_t ticket;
    pthread_mutex_t lock;
    pthread_cond_t cv;
    const struct mali_picture *picture;
    bool over, shown;
};
static bool source_failed(const struct mali_picture *p) {
    for (unsigned i = 0u; i < MALI_PICTURE_COMMITS; ++i)
        if (p->source_failed[i] && __atomic_load_n(p->source_failed[i], __ATOMIC_ACQUIRE)) return true;
    return false;
}
static void flip(void *ctx, enum malum_drm_turn turn) {
    struct flip *f = ctx;
    /* In the kernel's queue a lost stream has cancelled the flip itself. */
    if (turn == MALUM_DRM_TURN_NOW && source_failed(f->picture)) turn = MALUM_DRM_TURN_LOST;
    bool shown = turn == MALUM_DRM_TURN_ACCEPTED;
    if (turn == MALUM_DRM_TURN_NOW)
        shown = !mali_scanout_picture(f->conn, f->ticket, f->sid);
    else if (!shown)
        (void)mali_scanout_finish(f->conn, f->ticket, MALUM_MALI_CANCEL);
    pthread_mutex_lock(&f->lock);
    f->shown = shown;
    f->over = true;
    pthread_cond_signal(&f->cv);
    pthread_mutex_unlock(&f->lock);
}

int mali_picture_supported(const struct mali_picture *p) {
    const uint32_t pf = p->pixel_format;
    return (pf == 70u || pf == 71u || pf == 80u || pf == 81u || pf == 115u) && p->handle && p->width &&
           p->height && p->pitch && p->fit_w && p->fit_h;
}

static void blit_locked(struct mali_ctx *ctx, const struct mali_picture *p, struct pipe_resource *src,
                        const struct mali_fb_state *to) {
    if (p->fit_x > 0u || p->fit_y > 0u || p->fit_w < to->width || p->fit_h < to->height) {
        struct pipe_framebuffer_state fb;
        memset(&fb, 0, sizeof(fb));
        fb.width = to->width;
        fb.height = to->height;
        fb.nr_cbufs = 1u;
        fb.cbufs[0].texture = to->res;
        fb.cbufs[0].format = PIPE_FORMAT_B8G8R8A8_UNORM;
        cso_set_framebuffer(ctx->cso, &fb);
        union pipe_color_union black = {.f = {0.0f, 0.0f, 0.0f, 1.0f}};
        ctx->pipe->clear(ctx->pipe, PIPE_CLEAR_COLOR0, PIPE_MASK_RGBA, 0xFFu, NULL, &black, 0.0, 0);
        struct pipe_framebuffer_state empty_fb;
        memset(&empty_fb, 0, sizeof(empty_fb));
        cso_set_framebuffer(ctx->cso, &empty_fb);
    }

    struct pipe_blit_info blit;
    memset(&blit, 0, sizeof(blit));
    blit.src.resource = src;
    blit.src.level = 0u;
    blit.src.format = (p->pixel_format == 81u)   ? PIPE_FORMAT_B8G8R8A8_UNORM
                      : (p->pixel_format == 71u) ? PIPE_FORMAT_R8G8B8A8_UNORM
                                                 : src->format;
    blit.src.box = (struct pipe_box){
        .x = 0, .y = 0, .z = 0, .width = (int)p->width, .height = (int)p->height, .depth = 1};
    blit.dst.resource = to->res;
    blit.dst.level = 0u;
    /* WindowServer's half-float target is extended sRGB, encoded already (malum_half_byte in pixels.h). An
     * sRGB destination would encode it a second time and wash the picture out. */
    blit.dst.format = PIPE_FORMAT_B8G8R8A8_UNORM;
    blit.dst.box = (struct pipe_box){.x = (int)p->fit_x,
                                     .y = (int)p->fit_y,
                                     .z = 0,
                                     .width = (int)p->fit_w,
                                     .height = (int)p->fit_h,
                                     .depth = 1};
    blit.mask = PIPE_MASK_RGBA;
    blit.filter =
        (p->fit_w == p->width && p->fit_h == p->height) ? PIPE_TEX_FILTER_NEAREST : PIPE_TEX_FILTER_LINEAR;
    ctx->pipe->blit(ctx->pipe, &blit);
}

struct presentation {
    struct mali_job job;
    struct flip flip;
    struct mali_picture picture;
    uint32_t plane;
};

static int encode_picture(void *arg) {
    struct presentation *d = arg;
    struct mali_ctx *ctx = mali_ctx_get();
    const struct mali_picture *p = &d->picture;
    const uint32_t plane = d->plane;
    const uint64_t ticket = d->flip.ticket;
    const struct mfcs_texture mt = {
        .handle = p->handle,
        .offset = p->offset,
        .width = p->width,
        .height = p->height,
        .pitch = p->pitch,
        .pixel_format = p->pixel_format,
        .kind = MFCS_TEX_2D,
        .layers = 1u,
        .levels = 1u,
        .gpu_clean = p->gpu_clean,
        .surface_id = p->surface_id,
    };
    struct mali_job *job = &d->job;
    mali_sync_add_texture(&job->sync, &mt, false);
    job->kind = JOB_PRESENT;
    if (!mali_queue_admit(ctx, job)) return -1;
    if (source_failed(p)) {
        mali_queue_cancel(ctx, job);
        mali_ctx_unlock(ctx);
        return -1;
    }
    const struct mali_fb_state *to = &ctx->fb[plane];
    struct pipe_resource *src = NULL;
    int result = 0;
    if (ensure_scanout_fb_locked(ctx, plane) && p->fit_x < to->width && p->fit_y < to->height &&
        p->fit_w <= to->width - p->fit_x && p->fit_h <= to->height - p->fit_y) {
        bool in_place = false;
        src = mali_wrap_texture_2d(ctx, &mt, &in_place);
        if (src) result = in_place || mali_upload_fallback_tex(ctx, src, &mt) ? 1 : -1;
    }
    if (result != 1) {
        pipe_resource_reference(&src, NULL);
        mali_queue_cancel(ctx, job);
        mali_ctx_unlock(ctx);
        return result;
    }
    blit_locked(ctx, p, src, to);

    mali_queue_submit(ctx, job, NULL);
    /* A refused job may have the fence of the one before. */
    if (ticket &&
        (job->lost || malum_drm_flip_after(job->fence->syncobj, ticket, p->surface_id, flip, &d->flip)))
        flip(&d->flip, MALUM_DRM_TURN_LOST);
    pipe_resource_reference(&src, NULL);
    mali_ctx_unlock(ctx);
    return 1;
}

int mali_gallium_present(uint32_t conn, const struct mali_picture *p, uint32_t plane, uint64_t ticket) {
    if (plane > 1u || !mali_picture_supported(p)) return 0;
    struct mali_ctx *ctx = mali_ctx_get();
    if (!mali_ctx_init(conn)) return ctx->initialized ? -1 : 0;
    struct presentation d = {.plane = plane,
                             .picture = *p,
                             .flip = {.conn = conn,
                                      .sid = p->surface_id,
                                      .ticket = ticket,
                                      .picture = p,
                                      .lock = PTHREAD_MUTEX_INITIALIZER,
                                      .cv = PTHREAD_COND_INITIALIZER}};
    int result = mali_gpu_present(encode_picture, &d);
    if (result == 1) {
        // This thread waits for scanout. The next frame can already use the memory.
        mali_queue_unkeep();
        const bool ok = mali_queue_wait(ctx, &d.job);
        pthread_mutex_lock(&d.flip.lock);
        while (ticket && !d.flip.over)
            pthread_cond_wait(&d.flip.cv, &d.flip.lock);
        pthread_mutex_unlock(&d.flip.lock);
        result = mali_queue_finish(ctx, &d.job) && ok && (!ticket || d.flip.shown) ? 1 : -1;
    }
    pthread_cond_destroy(&d.flip.cv);
    pthread_mutex_destroy(&d.flip.lock);
    return result;
}

/* ---- What was committed, and the swaps that ask for it ---- */

/* WindowServer has two or three framebuffers. One that is gone from here can still be found by its ID. */
#define FRAMES 4u
static struct {
    pthread_mutex_t lock;
    struct mali_frame frame[FRAMES]; /* newest first */
    unsigned count;
} committed = {.lock = PTHREAD_MUTEX_INITIALIZER};

static struct mali_frame take_locked(unsigned at) {
    const struct mali_frame f = committed.frame[at];
    memmove(&committed.frame[at], &committed.frame[at + 1u], (--committed.count - at) * sizeof(f));
    return f;
}

static bool take(uint32_t surface, struct mali_frame *f) {
    bool found = false;
    pthread_mutex_lock(&committed.lock);
    for (unsigned i = 0u; i < committed.count && !found; ++i) {
        if (committed.frame[i].picture.surface_id != surface) continue;
        *f = take_locked(i);
        found = true;
    }
    pthread_mutex_unlock(&committed.lock);
    return found;
}

static void put_locked(const struct mali_frame *f, struct mali_frame *dropped) {
    if (committed.count == FRAMES) *dropped = take_locked(FRAMES - 1u);
    memmove(&committed.frame[1], &committed.frame[0], committed.count++ * sizeof(*f));
    committed.frame[0] = *f;
}

static void release_commits(struct mali_frame *f, const struct mali_show *with) {
    for (unsigned i = 0u; i < MALI_PICTURE_COMMITS; ++i) {
        if (f->commits[i]) with->release(f->commits[i]);
        f->commits[i] = NULL;
        f->picture.source_failed[i] = NULL;
    }
}

static void release_frame(struct mali_frame *f, const struct mali_show *with) {
    release_commits(f, with);
    if (f->texture) with->release(f->texture);
}

void mali_picture_commit(const struct mali_picture *p, void *texture, void *commit, const uint32_t *failed,
                         const struct mali_show *with) {
    struct mali_frame f = {0}, dropped = {0};
    void *old_texture = NULL, *old_commit = NULL;
    pthread_mutex_lock(&committed.lock);
    for (unsigned i = 0u; i < committed.count; ++i) {
        if (committed.frame[i].picture.surface_id != p->surface_id) continue;
        f = take_locked(i);
        old_texture = f.texture;
        break;
    }
    struct mali_picture next = *p;
    memcpy(next.source_failed, f.picture.source_failed, sizeof(next.source_failed));
    if (f.commits[0]) next.gpu_clean &= f.picture.gpu_clean; /* the CPU may have drawn the first part */
    f.picture = next;
    f.texture = texture;
    unsigned n = 0u;
    while (n < MALI_PICTURE_COMMITS && f.commits[n])
        ++n;
    if (n == MALI_PICTURE_COMMITS) {
        old_commit = f.commits[0];
        if (__atomic_load_n(f.picture.source_failed[0], __ATOMIC_ACQUIRE)) f.failed = 1;
        --n;
        memmove(&f.commits[0], &f.commits[1], n * sizeof(f.commits[0]));
        memmove(&f.picture.source_failed[0], &f.picture.source_failed[1],
                n * sizeof(f.picture.source_failed[0]));
    }
    f.commits[n] = commit;
    f.picture.source_failed[n] = failed;
    put_locked(&f, &dropped);
    pthread_mutex_unlock(&committed.lock);
    /* The last reference may wait for the queue. */
    if (old_commit) with->release(old_commit);
    if (old_texture) with->release(old_texture);
    release_frame(&dropped, with);
}

/* WindowServer may swap to the same picture again. */
static void give_back(struct mali_frame *f, const struct mali_show *with) {
    struct mali_frame dropped = {0};
    release_commits(f, with);
    f->failed = 0;
    pthread_mutex_lock(&committed.lock);
    bool newer = false;
    for (unsigned i = 0u; i < committed.count; ++i)
        newer |= committed.frame[i].picture.surface_id == f->picture.surface_id;
    if (newer)
        dropped = *f;
    else
        put_locked(f, &dropped);
    pthread_mutex_unlock(&committed.lock);
    release_frame(&dropped, with);
}

/* The kernel takes a picture of the CPU only while none of our streams runs. */
struct cpu_flip {
    uint32_t conn;
    uint64_t ticket;
};
static int cpu_flip(void *arg) {
    const struct cpu_flip *f = arg;
    mali_queue_wait_jobs();
    return mali_scanout_finish(f->conn, f->ticket, MALUM_MALI_CPU_DONE) ? -1 : 1;
}

int mali_swap_show(uint32_t conn, struct mali_swap *swap, const struct mali_show *with) {
    if (mali_gpu_child()) return -1;
    struct mali_frame f;
    uint64_t ticket = 0u;
    int plane = MALI_SCANOUT_BUSY, result = -1;
    // Three refresh periods at 60 Hz for a plane. The last acquire may itself wait for FS in the kernel.
    const uint64_t start = mali_now_us();
    for (;;) {
        memset(&f, 0, sizeof(f));
        if (!take(swap->surface, &f) && !with->find(swap->surface, &f)) {
            if (ticket) (void)mali_scanout_finish(conn, ticket, MALUM_MALI_CANCEL);
            return MALI_PICTURE_UNKNOWN;
        }
        /* Nothing that is committed from now on can get into the picture. */
        mali_queue_keep(f.picture.handle, f.picture.surface_id);
        mali_gpu_reserve_picture(f.picture.handle, f.picture.surface_id);
        bool newer = false;
        while (plane == MALI_SCANOUT_BUSY && !newer) {
            plane = mali_scanout_acquire(conn, &ticket);
            if (plane == MALI_SCANOUT_ERROR) break;
            newer = mali_swap_wait(conn, swap, 0u) > 0;
            if (plane != MALI_SCANOUT_BUSY || newer) break;
            if (mali_now_us() - start >= 50000u)
                plane = MALI_SCANOUT_ERROR;
            else
                nanosleep(&(struct timespec){0, 1000000}, NULL);
        }
        if (!newer) break;
        mali_gpu_cancel_picture();
        mali_queue_unkeep();
        give_back(&f, with);
    }
    const bool failed = f.failed || source_failed(&f.picture);
    if (plane != MALI_SCANOUT_ERROR && !failed)
        result = mali_gallium_present(conn, &f.picture, plane > 0 ? 1u : 0u, ticket);
    mali_gpu_cancel_picture();
    mali_queue_unkeep();
    if (!result) {
        /* What it reads is not kept any more, or it would wait for itself. */
        result = with->copy(&f, plane) ? 1 : -1;
        if (ticket && result == 1) result = mali_gpu_call(cpu_flip, &(struct cpu_flip){conn, ticket});
    }
    if (ticket && result != 1) (void)mali_scanout_finish(conn, ticket, MALUM_MALI_CANCEL);
    give_back(&f, with);
    return result == 1 ? 1 : -1;
}
