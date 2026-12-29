/* SPDX-License-Identifier: MIT */
/* One producer-visible FIFO up to Gallium submission. After flush, the fence
 * queue owns the resources. Keeping the head visible until run() returns
 * closes the gap between recording a BO use and publishing its fence. */
#include "mali_gallium_queue.h"
#include <pthread/qos.h>
#include <stdlib.h>

struct reply {
    int result;
    bool done;
};

struct command {
    int (*run)(void *);
    void *arg;
    struct reply *reply;
    struct mfrp_ticket *ticket;
    uint64_t bytes;
    struct mali_sync_set uses;
};

static struct {
    pthread_mutex_t lock;
    pthread_cond_t work, changed;
    pthread_t owner;
    struct command ring[MALI_QUEUE_MAX];
    uint64_t head, tail, bytes;
    struct command *picture; /* reserved, and not filled yet */
    uint32_t picture_handle, picture_sid;
    struct mali_disposal *garbage;
    _Atomic bool started;
    bool stopping;
} gpu = {
    .lock = PTHREAD_MUTEX_INITIALIZER, .work = PTHREAD_COND_INITIALIZER, .changed = PTHREAD_COND_INITIALIZER};
static pthread_once_t once = PTHREAD_ONCE_INIT;
static _Thread_local bool owner;
static _Atomic bool inherited;

bool mali_gpu_child(void) {
    return atomic_load(&inherited);
}
bool mali_gpu_owner(void) {
    return owner && !mali_gpu_child();
}

static void after_fork(void) {
    // The parent's IOKit connection, locks and threads cannot be adopted by the child.
    atomic_store(&inherited, true);
}

/* The picture waits for the display. Only what writes its memory has to wait with it: the rest of the next frame
 * goes first, or the GPU would idle until the display is free, and with it whoever waits for that frame. */
static bool pass_picture_locked(void) {
    struct command *c = gpu.picture, *next = c + 1 == gpu.ring + MALI_QUEUE_MAX ? gpu.ring : c + 1;
    if (gpu.tail - gpu.head < 2u || !next->ticket) return false;
    const struct mali_sync_set *s = &next->uses;
    if (s->uses_all || (gpu.picture_sid && mali_sync_writes_sid(s, gpu.picture_sid))) return false;
    for (unsigned i = 0; i < s->use_count; ++i) {
        const struct mali_bo_use *u = &s->uses[i];
        if ((u->flags & MALI_USE_WRITES) &&
            (u->handle == gpu.picture_handle || (gpu.picture_sid && u->sid == gpu.picture_sid)))
            return false;
    }
    c->run = next->run;
    c->arg = next->arg;
    c->ticket = next->ticket;
    c->bytes = next->bytes;
    mali_sync_copy(&c->uses, &next->uses);
    /* As reserve_locked() left the picture's place. Without a ticket nobody looks at `uses`. */
    next->run = NULL;
    next->arg = NULL;
    next->ticket = NULL;
    next->bytes = 0;
    gpu.picture = next;
    return true;
}

static void *replay(void *unused) {
    (void)unused;
    owner = true;
    bool fences_done = false;
    pthread_mutex_lock(&gpu.lock);
    for (;;) {
        if (gpu.garbage) {
            struct mali_disposal *d = gpu.garbage;
            gpu.garbage = d->next;
            pthread_mutex_unlock(&gpu.lock);
            d->destroy(d->object);
            pthread_mutex_lock(&gpu.lock);
            continue;
        }
        struct command *c = &gpu.ring[gpu.head % MALI_QUEUE_MAX];
        if (gpu.head == gpu.tail || c == gpu.picture) {
            if (gpu.stopping && gpu.head == gpu.tail) {
                if (fences_done) break;
                pthread_mutex_unlock(&gpu.lock);
                mali_queue_shutdown();
                pthread_mutex_lock(&gpu.lock);
                fences_done = true;
                continue; // Last fence may have retired a render pipeline.
            }
            if (gpu.head != gpu.tail && pass_picture_locked()) continue;
            pthread_cond_wait(&gpu.work, &gpu.lock);
            continue;
        }
        pthread_mutex_unlock(&gpu.lock);
        const int result = c->run ? c->run(c->arg) : 0;
        // On success the ticket already belongs to the fence thread, which
        // may even have freed its owner before run returned.
        if (!result && c->ticket) mali_queue_resolved(c->ticket, false);
        pthread_mutex_lock(&gpu.lock);
        if (c->reply) *c->reply = (struct reply){result, true};
        gpu.bytes -= c->bytes;
        ++gpu.head;
        pthread_cond_broadcast(&gpu.changed);
    }
    pthread_mutex_unlock(&gpu.lock);
    return NULL;
}

static void stop(void) {
    if (mali_gpu_child() || owner || !gpu.started) return;
    pthread_mutex_lock(&gpu.lock);
    gpu.stopping = true;
    gpu.picture = NULL;
    pthread_cond_broadcast(&gpu.work);
    pthread_cond_broadcast(&gpu.changed);
    pthread_mutex_unlock(&gpu.lock);
    pthread_join(gpu.owner, NULL);
}

static void start(void) {
    pthread_attr_t attr;
    if (pthread_atfork(NULL, NULL, after_fork) || pthread_attr_init(&attr)) return;
    if (!pthread_attr_set_qos_class_np(&attr, QOS_CLASS_USER_INTERACTIVE, 0) && !atexit(stop))
        gpu.started = pthread_create(&gpu.owner, &attr, replay, NULL) == 0;
    pthread_attr_destroy(&attr);
}

// CSOs can lose their last reference on the fence thread. It must never
// wait for space in a queue whose consumer may itself be waiting for a fence.
void mali_gpu_dispose(struct mali_disposal *d, void (*destroy)(void *), void *object) {
    if (mali_gpu_child()) return;
    if (owner) {
        destroy(object);
        return;
    }
    pthread_mutex_lock(&gpu.lock);
    *d = (struct mali_disposal){gpu.garbage, destroy, object};
    gpu.garbage = d;
    pthread_cond_signal(&gpu.work);
    pthread_mutex_unlock(&gpu.lock);
}

static struct command *reserve_locked(uint64_t bytes) {
    while (!gpu.stopping &&
           (gpu.tail - gpu.head == MALI_QUEUE_MAX ||
            (gpu.head != gpu.tail && (bytes > MALI_QUEUE_BYTES || gpu.bytes > MALI_QUEUE_BYTES - bytes))))
        pthread_cond_wait(&gpu.changed, &gpu.lock);
    if (gpu.stopping) return NULL;
    struct command *c = &gpu.ring[gpu.tail++ % MALI_QUEUE_MAX];
    gpu.bytes += bytes;
    c->bytes = bytes;
    c->reply = NULL;
    c->ticket = NULL;
    c->run = NULL;
    c->arg = NULL;
    return c;
}

bool mali_gpu_record(int (*run)(void *), void *arg, const struct mali_job *job, struct mfrp_ticket *ticket) {
    if (mali_gpu_child() || !gpu.started) return false;
    pthread_mutex_lock(&gpu.lock);
    struct command *c = reserve_locked(job->arena_bytes + job->sync.staged_bytes);
    if (c) {
        c->run = run;
        c->arg = arg;
        mali_sync_copy(&c->uses, &job->sync);
        c->ticket = ticket;
        __atomic_add_fetch(&ticket->outstanding, 1u, __ATOMIC_RELEASE);
        __atomic_add_fetch(&ticket->queued, 1u, __ATOMIC_RELEASE);
        pthread_cond_signal(&gpu.work);
    }
    pthread_mutex_unlock(&gpu.lock);
    return c != NULL;
}

static int call(int (*run)(void *), void *arg, bool picture) {
    if (mali_gpu_child()) return 0;
    if (owner) return run(arg);
    pthread_once(&once, start);
    if (!gpu.started) return 0;
    struct reply r = {0};
    pthread_mutex_lock(&gpu.lock);
    struct command *c = picture && gpu.picture ? gpu.picture : reserve_locked(0);
    if (c) {
        if (picture) gpu.picture = NULL;
        c->run = run;
        c->arg = arg;
        c->reply = &r;
        pthread_cond_signal(&gpu.work);
        while (!r.done)
            pthread_cond_wait(&gpu.changed, &gpu.lock);
    }
    pthread_mutex_unlock(&gpu.lock);
    return r.result;
}

int mali_gpu_call(int (*run)(void *), void *arg) {
    return call(run, arg, false);
}

// Reserve the blit's place before another command buffer can overwrite its source.
// The show thread fills it after acquire, or releases it on every error path.
void mali_gpu_reserve_picture(uint32_t handle, uint32_t sid) {
    if (!mali_ctx_get()->initialized || mali_gpu_child()) return;
    pthread_mutex_lock(&gpu.lock);
    gpu.picture = reserve_locked(0);
    gpu.picture_handle = handle;
    gpu.picture_sid = sid;
    pthread_cond_signal(&gpu.work);
    pthread_mutex_unlock(&gpu.lock);
}

int mali_gpu_present(int (*run)(void *), void *arg) {
    return call(run, arg, true);
}

void mali_gpu_cancel_picture(void) {
    pthread_mutex_lock(&gpu.lock);
    gpu.picture = NULL;
    pthread_cond_signal(&gpu.work);
    pthread_mutex_unlock(&gpu.lock);
}

bool mali_gpu_access(uint32_t handle, uint32_t sid, uint64_t lo, uint64_t hi, bool wait,
                     enum mali_access how) {
    if (owner || mali_gpu_child()) return false;
    pthread_mutex_lock(&gpu.lock);
    const uint64_t end = gpu.tail;
    bool found = false;
again:;
    uint64_t until = gpu.head;
    for (uint64_t i = gpu.head; i < end; ++i) {
        const struct command *c = &gpu.ring[i % MALI_QUEUE_MAX];
        if (!handle && !sid) {
            until = i + 1;
            continue;
        }
        if (!c->ticket) continue;
        if (c->uses.uses_all) until = i + 1;
        for (unsigned j = 0; j < c->uses.use_count; ++j) {
            const struct mali_bo_use *u = &c->uses.uses[j];
            if (handle != u->handle && !(sid && sid == u->sid)) continue;
            if (how == MALI_ACCESS_OWES_INV && !(u->flags & MALI_USE_OWES_INV)) continue;
            if (how != MALI_ACCESS_NAMES && u->noted && !(u->flags & MALI_USE_WRITES) &&
                (hi <= u->lo || lo >= u->hi))
                continue;
            until = i + 1;
            break;
        }
    }
    found |= until != gpu.head;
    if (wait && until != gpu.head) {
        pthread_cond_wait(&gpu.changed, &gpu.lock);
        goto again; /* commands move forward past the picture */
    }
    pthread_mutex_unlock(&gpu.lock);
    return found;
}
