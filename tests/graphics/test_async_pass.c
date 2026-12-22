/* Ordered render passes (mfrp_set_async, "asyncpass") against the offline
 * backend: texture copies and dependent jobs join the kernel queue instead
 * of waiting on the CPU for the passes before them. */
#define mf_iokit_finish_cl finish_for_test
#define mf_iokit_submit_cl_async submit_for_test
#define mf_iokit_submit_tfu_async tfu_for_test
#define mf_iokit_wait_seqno wait_for_test
#include "mfcs.c"
#undef mf_iokit_finish_cl
#undef mf_iokit_submit_cl_async
#undef mf_iokit_submit_tfu_async
#undef mf_iokit_wait_seqno
#include "mfv3d_offline.h"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)
static struct mf_offline gpu;
static const enum mf_format fmt = MF_FORMAT_RGBA8_UNORM;
static uint64_t seq, completed;
static unsigned retired, waits, queued_tfus;
static bool gpu_ok = true;

uint64_t submit_for_test(struct mf_iokit *io, const struct mf_submit_cl *cl, bool *post)
{
   CHECK(io == &g_kio);
   *post = false;
   return ++seq;
}
bool finish_for_test(struct mf_iokit *io, const struct mf_submit_cl *cl, uint64_t s, bool post)
{
   CHECK(io == &g_kio && s && s <= seq);
   if (s > completed) completed = s;
   retired++;
   return gpu_ok;
}
uint64_t tfu_for_test(struct mf_iokit *io, const struct mf_submit_tfu *t)
{
   /* only a GPU-only destination is queued: nobody syncs it afterwards */
   CHECK(io == &g_kio && t->bo_handles[0] && (t->bo_post_nosync_mask & 1u));
   queued_tfus++;
   return ++seq;
}
bool wait_for_test(struct mf_iokit *io, uint64_t s)
{
   CHECK(io == &g_kio && s && s <= seq);
   if (s > completed) completed = s;
   waits++;
   return true;
}

/* a queued pass that writes the allocation */
static struct mfrp_pass *writer(struct mfrp_ticket *ticket, uint32_t handle, uint32_t va)
{
   struct mfrp_pass *p = calloc(1, sizeof(*p));
   CHECK(in_flight_count < RP_MAX_POOLS - 1 && p && rp_wrap_ex(p, handle, va, 16384, true, true, false));
   mfrp_enqueue(p, ticket);
   ticket->outstanding++;
   p->receipt = ++seq;
   p->writes_memory = true;
   in_flight[in_flight_count++] = p;
   g_kio_used->render_pending++;
   return p;
}

/* A texture the previous pass drew, sampled by the next one. */
static void copies(void)
{
   struct mfrp_ticket ticket = {0};
   char err[256];
   struct mf_bo *src = mf_bo_create(&g_dev, 16384, "async_src");
   CHECK(src);
   struct mfcs_texture tex = { .handle = src->handle, .va = src->offset, .width = 64, .height = 32,
      .pitch = 256, .pixel_format = 70, .gen = 1, .levels = 1 };
   mfrp_set_async(1);
   writer(&ticket, src->handle, src->offset);
   struct mfrp_pass *p = calloc(1, sizeof(*p));
   CHECK(p && rp_shadow(p, &tex, fmt, err, sizeof(err)));
   CHECK(rp_copy_shadows(p, err, sizeof(err)));
   CHECK(in_flight_count == 1 && !retired && queued_tfus == 1 && !gpu.tfu_count);
   CHECK(p->copy_receipt == seq);
   /* dropped before its own job: the shadow is reused only after the copy */
   rp_pass_free_locked(p);
   CHECK(waits == 1 && completed == seq && in_flight_count == 1);

   /* the same without ordering: the writer retires, then the copy runs now */
   mfrp_set_async(0);
   ++tex.gen;
   p = calloc(1, sizeof(*p));
   CHECK(p && rp_shadow(p, &tex, fmt, err, sizeof(err)));
   CHECK(!in_flight_count && retired == 1);
   CHECK(rp_copy_shadows(p, err, sizeof(err)));
   CHECK(queued_tfus == 1 && gpu.tfu_count == 1 && !p->copy_receipt);
   rp_pass_free_locked(p);
   CHECK(waits == 1 && !ticket.outstanding);
   mf_bo_destroy(&g_dev, src);
}

static struct mfrp_pass *target(struct mfrp_ticket *ticket, uint32_t handle)
{
   struct mfrp_pass *p = calloc(1, sizeof(*p));
   CHECK(p);
   struct mf_bo *bo = rp_wrap_ex(p, handle, handle * 16384, 8192, true, true, false);
   CHECK(bo);
   p->nrt = p->samples = p->layers = p->njobs = 1;
   p->width = 64;
   p->height = 32;
   p->rts[0].store = true;
   p->rts[0].load = MF_LOAD_LOAD;
   mf_surface_init_raster(&p->rts[0].surf, bo, 0, 64, 32, 256, MF_FORMAT_BGRA8_UNORM);
   p->job.rt[0] = p->rts[0];
   p->job.store_bounds = (struct mf_rect){0, 0, 64, 32};
   mfrp_enqueue(p, ticket);
   return p;
}

/* A pass that draws over the previous pass's target. */
static void submits(void)
{
   struct mfrp_ticket ticket = {0};
   struct mf_submit_cl cl = {0};
   const unsigned before = retired;
   mfrp_set_async(1);
   writer(&ticket, 50, 50 * 16384);
   CHECK(mfrp_resource_busy(50) && !mfrp_resource_busy(51) && !mfrp_resource_busy(0));
   struct mfrp_pass *p = target(&ticket, 50);
   CHECK(rp_submit_render(p, &cl, true) && p->receipt == seq);
   CHECK(in_flight_count == 2 && retired == before && ticket.queued == 1);
   /* a job synced from user space before it is queued still waits */
   cl.prefer_userspace_sync = true;
   CHECK(rp_submit_render(target(&ticket, 50), &cl, true));
   CHECK(in_flight_count == 1 && retired == before + 2 && ticket.queued == 2);
   cl.prefer_userspace_sync = false;
   mfrp_set_async(0);
   CHECK(rp_submit_render(target(&ticket, 50), &cl, true));
   CHECK(in_flight_count == 1 && retired == before + 3 && ticket.queued == 3);
   /* A pass that goes on after its job (rp_split) is not queued, also when it was resumed and so has a ticket:
    * it would be freed under its encoder. */
   mfrp_set_async(1);
   p = target(&ticket, 50);
   CHECK(rp_submit_render(p, &cl, false) && !p->receipt && in_flight_count == 1);
   rp_pass_free_locked(p);
   mfrp_set_async(0);
   CHECK(mfrp_finish(&ticket) && !ticket.outstanding && !in_flight_count && !g_kio.render_pending);
   CHECK(!mfrp_resource_busy(50));
}

/* airfold: passes the compositor took into its own job stay whole until that job has run. */
static uint64_t job_open, job_done;
static unsigned finishes, flushes, befores;
static bool job_ok = true;
static void fold_before(const struct mfws_use *target, const struct mfws_use *uses, unsigned n, int how) {
    CHECK(target->handle && (n == 0 || uses));
    (void)how;
    befores++;
}
static uint64_t fold_into(const struct mf_job *job, const struct mfws_use *uses, unsigned n) {
    CHECK(job && uses);
    (void)n;
    return job_open;
}
static int fold_finish(uint64_t id) {
    CHECK(id == job_open || id == job_done);
    job_done = id;
    finishes++;
    return job_ok;
}
static void fold_flush(void) {
    flushes++;
}
static unsigned marks, whole;
static void marked(uint32_t sid, uint32_t w, uint32_t h, uint32_t x0, uint32_t y0, uint32_t x1, uint32_t y1) {
    CHECK(sid == 9 && w == 1920 && h == 1080);
    marks++;
    whole += !x1;
}
static struct mfrp_pass *display_pass(struct mfrp_ticket *ticket, uint32_t handle, uint32_t input) {
    struct mfrp_pass *p = target(ticket, handle);
    p->width = 1920;
    p->height = 1080;
    mf_surface_init_raster(&p->rts[0].surf, p->rts[0].surf.bo, 0, 1920, 1080, 1920 * 8, MF_FORMAT_RGBA16F);
    p->job.rt[0] = p->rts[0];
    p->job.nrt = 1;
    p->job.general = true;
    p->job.draw_count = 1;
    p->job.bb_x1 = p->job.bb_y1 = 64;
    p->job.width = 1920;
    p->job.height = 1080;
    p->job.tile_w = 64;
    p->job.tile_h = 32;
    p->rts[0].surf.bo->surface_id = 9;
    p->output = (struct mfrp_output){9, handle, 1920, 1080, 1920 * 8, marked};
    CHECK(rp_wrap_ex(p, input, input * 16384, 4096, true, true, true));
    return p;
}
static void folds(void) {
    static const struct mfrp_fold_ops ops = {fold_before, fold_into, fold_finish, fold_flush};
    struct mfrp_ticket ticket = {0}, other = {0};
    mfrp_set_async(1);
    struct mfrp_pass *p = display_pass(&ticket, 60, 61);
    CHECK(!rp_can_fold(p)); /* no compositor */
    mfrp_set_fold(&ops);
    CHECK(rp_can_fold(p));
    p->writes_memory = true;
    CHECK(!rp_can_fold(p));
    p->writes_memory = false;
    struct mfws_use uses[RP_FOLD_USES];
    CHECK(rp_uses(p, uses) == 1 && uses[0].handle == 61);
    CHECK(rp_wrap_ex(p, 60, 60 * 16384, 8192, true, true, false) == p->rts[0].surf.bo && p->reads_target);
    CHECK(rp_uses(p, uses) == 2);

    job_open = 0;
    CHECK(!rp_fold_locked(p) && !ticket.held); /* declined: it runs as its own job */
    job_open = 1;
    CHECK(rp_fold_locked(p) && ticket.held == 1 && marks == 1 && !whole && !finishes);
    CHECK(rp_fold_locked(display_pass(&other, 60, 62)) && held_count == 2);
    CHECK(mfrp_resource_busy(61) && mfrp_resource_busy(62) && !mfrp_resource_busy(63));
    /* what the compositor itself waits for */
    mfrp_draw_barrier();
    mfrp_wait_draw(61);
    CHECK(held_count == 2 && !finishes);
    /* memory pressure must not run the compositor's job from inside the compositor */
    mfrp_reclaim();
    CHECK(held_count == 2 && !finishes);
    /* the CPU needs the first pass's input: the second stays */
    mfrp_wait_resource(61);
    CHECK(held_count == 1 && finishes == 1 && !ticket.held && other.held == 1 && mfrp_finish(&ticket));
    CHECK(mfrp_finish(&other) && !held_count && finishes == 2 && marks == 2);

    /* a job that failed: the damage is the whole picture, the command buffer hears of it */
    CHECK(rp_fold_locked(display_pass(&ticket, 60, 61)));
    job_ok = false;
    mfrp_desktop_barrier();
    CHECK(!held_count && whole == 1 && !mfrp_finish(&ticket));
    job_ok = true;

    /* the oldest gives way when there is no room */
    memset(&ticket, 0, sizeof(ticket));
    finishes = 0;
    for (unsigned i = 0; i < RP_MAX_HELD + 2; i++)
        CHECK(rp_fold_locked(display_pass(&ticket, 60, 61)));
    CHECK(held_count == RP_MAX_HELD && finishes == 2 && ticket.held == RP_MAX_HELD);
    /* a pass in flight that writes what a folded one reads is done first */
    const unsigned before = retired;
    writer(&other, 64, 64 * 16384);
    CHECK(rp_fold_locked(display_pass(&ticket, 60, 64)) && retired == before + 1);
    /* "foldqueue": the kernel runs that pass first, so it is left alone, unless the CPU cleans the memory
     * before the job or a vertex stage reads it */
    mfrp_set_async(2);
    writer(&other, 64, 64 * 16384);
    CHECK(rp_fold_locked(display_pass(&ticket, 60, 64)) && in_flight_count == 1);
    struct mfrp_pass *next = display_pass(&ticket, 60, 65);
    rp_wrap_ex(next, 64, 64 * 16384, 4096, true, true, true)->binning = true;
    CHECK(rp_fold_locked(next) && !in_flight_count && retired == before + 2);
    writer(&other, 64, 64 * 16384);
    next = display_pass(&ticket, 60, 65);
    CHECK(rp_wrap_ex(next, 64, 64 * 16384, 4096, false, true, true));
    CHECK(rp_fold_locked(next) && !in_flight_count && retired == before + 3);
    /* two reads never wait for each other */
    writer(&other, 66, 66 * 16384);
    CHECK(rp_wrap_ex(in_flight[0], 64, 64 * 16384, 4096, false, true, true));
    in_flight[0]->writes_memory = false;
    next = display_pass(&ticket, 60, 65);
    CHECK(rp_wrap_ex(next, 64, 64 * 16384, 4096, false, true, true));
    CHECK(rp_fold_locked(next) && in_flight_count == 1);
    mfrp_draw_barrier();
    /* declined: the compositor has submitted its work, and the pass follows it without a flush */
    job_open = 0;
    flushes = 0;
    CHECK(!rp_fold_locked(display_pass(&ticket, 60, 61)) && !flushes);
    mfrp_set_async(1);
    CHECK(!rp_fold_locked(display_pass(&ticket, 60, 61)) && flushes == 1);
    job_open = 1;
    mfrp_set_fold(NULL);
    CHECK(!held_count && !ticket.held && mfrp_finish(&ticket));
    mfrp_set_async(0);
}

/* Waiting for what a pass uses finishes it and every older one, and frees them. The newer ones stay. */
static void held_order(void) {
    static const struct mfrp_fold_ops ops = {fold_before, fold_into, fold_finish, fold_flush};
    struct mfrp_ticket ticket = {0};
    mfrp_set_fold(&ops);
    /* only the newest of six uses 105, only the second newest 104 */
    for (unsigned last = 104; last <= 105; last++) {
        finishes = 0;
        for (uint32_t i = 0; i < 6; i++)
            CHECK(rp_fold_locked(display_pass(&ticket, 60, 100 + i)));
        mfrp_wait_resource(last);
        CHECK(held_count == 105 - last && finishes == last - 99 && ticket.held == held_count);
        CHECK(!mfrp_resource_busy(last) && mfrp_resource_busy(105) == (last == 104));
        mfrp_desktop_barrier();
        CHECK(!held_count && !ticket.held);
    }
    /* random frames against a list of the inputs */
    uint32_t input[RP_MAX_HELD], n = 0, seed = 1;
    for (unsigned step = 0; step < 20000; step++) {
        seed = seed * 1664525u + 1013904223u;
        const uint32_t r = (seed >> 8) % 16, h = 100 + (seed >> 16) % 8;
        uint32_t gone = 0;
        if (r < 11) {
            CHECK(rp_fold_locked(display_pass(&ticket, 60, h)));
            if (n == RP_MAX_HELD) memmove(input, input + 1, --n * sizeof(input[0]));
            input[n++] = h;
        } else if (r < 14) {
            mfrp_wait_resource(h);
            for (uint32_t i = 0; i < n; i++)
                if (input[i] == h) gone = i + 1;
        } else if (r == 14) {
            mfrp_wait_resource(60); /* the target of all of them */
            gone = n;
        } else {
            mfrp_wait_draw(h);
        }
        n -= gone;
        memmove(input, input + gone, n * sizeof(input[0]));
        CHECK(held_count == n && ticket.held == n);
        for (uint32_t i = 0; i < n; i++)
            CHECK(rp_pass_uses(held[i], input[i]));
    }
    mfrp_set_fold(NULL);
    CHECK(!held_count && mfrp_finish(&ticket));
}

/* csasync: a dispatch that is not waited for keeps its memory, and counts as a pass. */
static struct mfcs_pipeline *kernel(void) {
    struct mfcs_pipeline *k = calloc(1, sizeof(*k));
    CHECK(k);
    k->tex_read_mask = 1;
    k->tex_write_mask = 2;
    return k;
}
static void dispatch(const struct mfcs_pipeline *k, struct mfrp_ticket *ticket, uint32_t in, uint32_t out,
                     struct mf_bo **scratch) {
    struct mfcs_bindings b = {.ticket = ticket};
    struct mf_bo *mem = NULL, *unif = NULL;
    for (unsigned i = 0; i < 2; i++)
        b.textures[i] = (struct mfcs_texture){.handle = i ? out : in,
                                              .va = (i ? out : in) * 16384,
                                              .width = 64,
                                              .height = 32,
                                              .pitch = 256,
                                              .pixel_format = 70,
                                              .levels = 1,
                                              .gpu_clean = 1};
    pthread_mutex_lock(&g_lock);
    cs_wait_uses_locked(k, &b);
    struct mfrp_pass *p = cs_pass_new_locked(4096, &mem, &unif);
    CHECK(p && mem != unif && mem->size >= SCRATCH_SIZE && unif->size >= 4096);
    /* the memory of a job that is still queued is never handed out again */
    for (unsigned i = 0; i < in_flight_count; i++)
        for (unsigned a = 0; a < in_flight[i]->narena; a++)
            CHECK(in_flight[i]->arena[a] != mem && in_flight[i]->arena[a] != unif);
    memset(mem->map, 0xa5, SCRATCH_SIZE);
    memset(unif->map, 0x5a, 4096);
    CHECK(cs_pass_queued_locked(p, k, &b, NULL, 0, ++seq));
    pthread_mutex_unlock(&g_lock);
    if (scratch) *scratch = mem;
}
static void computes(void) {
    static const struct mfrp_fold_ops ops = {fold_before, fold_into, fold_finish, fold_flush};
    struct mfrp_ticket ticket = {0}, other = {0};
    struct mfcs_pipeline *k = kernel();
    struct mf_bo *first, *second;
    mfrp_set_async(2);
    mfrp_set_depth(9);
    unsigned before = retired;
    dispatch(k, &ticket, 70, 71, &first);
    dispatch(k, &other, 71, 72, &second); /* reads what the first one writes: the kernel keeps the order */
    CHECK(first != second && in_flight_count == 2 && retired == before);
    CHECK(ticket.outstanding == 1 && ticket.queued == 1 && mfrp_resource_busy(70) && mfrp_resource_busy(72));
    /* the CPU wants the first one's output: the second one stays */
    mfrp_wait_resource(70);
    CHECK(in_flight_count == 1 && retired == before + 1 && !ticket.outstanding && mfrp_finish(&ticket));
    CHECK(mfrp_finish(&other) && !in_flight_count && !g_kio.render_pending && !mfrp_resource_busy(72));

    /* a folded pass that samples the output waits only when a vertex stage reads it */
    job_open = 1;
    mfrp_set_fold(&ops);
    before = retired;
    dispatch(k, &ticket, 70, 71, NULL);
    struct mfrp_pass *p = display_pass(&other, 60, 65);
    CHECK(rp_wrap_ex(p, 71, 71 * 16384, 4096, true, true, true) && rp_fold_locked(p));
    CHECK(in_flight_count == 1 && retired == before);
    p = display_pass(&other, 60, 65);
    rp_wrap_ex(p, 71, 71 * 16384, 4096, true, true, true)->binning = true;
    CHECK(rp_fold_locked(p) && !in_flight_count && retired == before + 1);
    /* reading the same input is no reason either way */
    dispatch(k, &ticket, 70, 71, NULL);
    p = display_pass(&other, 60, 65);
    rp_wrap_ex(p, 70, 70 * 16384, 4096, true, true, true)->binning = true;
    CHECK(rp_fold_locked(p) && in_flight_count == 1);
    mfrp_desktop_barrier();
    mfrp_set_fold(NULL);
    CHECK(!in_flight_count && !held_count);

    /* the queue has a limit, which may shrink while it is full */
    for (unsigned i = 0; i < 12; i++) {
        dispatch(k, &ticket, 70 + i % 3, 80 + i, NULL);
        CHECK(in_flight_count == (i < 9 ? i + 1 : 9));
    }
    mfrp_set_depth(3);
    dispatch(k, &ticket, 70, 71, NULL);
    CHECK(in_flight_count == 3 && ticket.outstanding == 3);
    /* the kernel's code goes away: its jobs are done first */
    mfcs_pipeline_destroy(k);
    CHECK(!in_flight_count && !ticket.outstanding && mfrp_finish(&ticket));

    /* a job that failed: its command buffer hears of it, and dispatches are waited for from then on */
    memset(&ticket, 0, sizeof(ticket));
    k = kernel();
    gpu_ok = false;
    dispatch(k, &ticket, 70, 71, NULL);
    CHECK(!mfrp_finish(&ticket) && g_cs_async_failed && !in_flight_count);
    gpu_ok = true;
    g_cs_async_failed = false;
    mfcs_pipeline_destroy(k);
    mfrp_set_async(0);
}

/* The compositor's thread folds and waits while others release resources and run out of memory. */
static _Atomic bool threads_done;
static void *other_thread(void *arg) {
    uint32_t seed = (uint32_t)(uintptr_t)arg;
    while (!threads_done) {
        seed = seed * 1664525u + 1013904223u;
        const uint32_t h = 100 + (seed >> 16) % 8;
        switch ((seed >> 8) % 5) {
        case 0:
            mfrp_wait_resource(h);
            break;
        case 1:
            (void)mfrp_resource_busy(h);
            break;
        case 2:
            mfrp_desktop_barrier();
            break;
        case 3:
            (void)mfrp_reclaim();
            break;
        default:
            mfrp_wait_draw(h);
        }
    }
    return NULL;
}
static void threads(void) {
    static const struct mfrp_fold_ops ops = {fold_before, fold_into, fold_finish, fold_flush};
    struct mfrp_ticket ticket = {0};
    pthread_t t[3];
    struct mfcs_pipeline *k = kernel();
    job_open = 1;
    mfrp_set_async(2);
    mfrp_set_depth(9);
    mfrp_set_fold(&ops);
    for (uintptr_t i = 0; i < 3; i++)
        CHECK(!pthread_create(&t[i], NULL, other_thread, (void *)(i + 1)));
    for (uint32_t step = 0; step < 20000; step++) {
        struct mfrp_pass *p = display_pass(&ticket, 60, 100 + step * 5 % 8);
        pthread_mutex_lock(&g_lock);
        CHECK(rp_fold_locked(p));
        pthread_mutex_unlock(&g_lock);
        if (step % 3 == 0) dispatch(k, &ticket, 100 + step % 8, 100 + step * 3 % 8, NULL);
        if (step % 7 == 0) mfrp_wait_resource(100 + step % 8);
        if (step % 61 == 0) CHECK(mfrp_finish(&ticket) && !__atomic_load_n(&ticket.held, __ATOMIC_ACQUIRE));
    }
    threads_done = true;
    for (int i = 0; i < 3; i++)
        CHECK(!pthread_join(t[i], NULL));
    mfrp_set_fold(NULL);
    mfcs_pipeline_destroy(k);
    CHECK(!held_count && !in_flight_count && mfrp_finish(&ticket));
    mfrp_set_depth(3);
    mfrp_set_async(0);
}

int main(int argc, char **argv) {
    mf_offline_init(&gpu);
    CHECK(mf_device_init(&g_dev, &mf_offline_ops, &gpu));
    g_ok = true;
    g_kio_used = &g_kio;
    g_kio.queued_compute = true;
    if (argc > 1 && !strcmp(argv[1], "threads")) {
        threads();
        puts("async_pass threads: ok");
        return 0;
    }
    copies();
    submits();
    folds();
    held_order();
    computes();
    threads();
    g_kio.queued_compute = false;
    g_kio_used = NULL;
    CHECK(!rp_ordered());
    puts("async_pass: ok");
    return 0;
}
