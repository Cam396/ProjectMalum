/* The order of merged compositor jobs, without a GPU: tests/pi/merge_sequence.h frames run on a
 * recording back end. Every draw is found again in the command lists by its clip window, and two that
 * touch the same memory (one of them writing) must be there in the order they were asked for. */
#include "../pi/merge_sequence.h"

#include "mfv3d_offline.h"

int mfws_init_backend(const struct mf_backend_ops *ops, void *backend, const char *log_path,
                      const char *cache_dir);
extern int mfws_force_bin_window;

static struct mf_offline g_off;
static struct mf_device g_dev;
static struct ms_scene g_scene;
static unsigned g_ran[MS_MAX_OPS], g_nran, g_jobs, g_bad;
static bool g_done[MS_MAX_OPS];

#define FAIL(...)                                                                                            \
    do {                                                                                                     \
        if (g_bad++ < 20) {                                                                                  \
            printf("FAIL: " __VA_ARGS__);                                                                    \
            printf("\n");                                                                                    \
        }                                                                                                    \
    } while (0)

static const struct mf_bo *bo_at(uint32_t va) {
    for (uint32_t i = 0; i < g_off.bo_count; i++)
        if (g_off.bos[i] && va >= g_off.bos[i]->offset && va - g_off.bos[i]->offset < g_off.bos[i]->size)
            return g_off.bos[i];
    return NULL;
}

static bool touches(const struct ms_op *op, int surface) {
    return op->dst == surface || op->reads[0] == surface || op->reads[1] == surface;
}

static bool conflict(const struct ms_op *a, const struct ms_op *b) {
    return a->dst >= 0 && b->dst >= 0 && (touches(b, a->dst) || touches(a, b->dst));
}

static void ran(unsigned tag) {
    g_done[tag] = true;
    g_ran[g_nran++] = tag;
}

/* a clear is in the render list, by the colour's first 32 bits as the tile buffer holds them */
static void find_clear(const struct mf_submit_cl *s) {
    const struct mf_bo *bo = bo_at(s->rcl_start);
    const uint8_t *p = bo ? (const uint8_t *)bo->map + (s->rcl_start - bo->offset) : NULL;
    const uint32_t n = s->rcl_end - s->rcl_start;
    for (unsigned tag = 0; p && tag < g_scene.nop; tag++) {
        const struct ms_op *op = &g_scene.op[tag];
        if (!op->clear || op->dst < 0 || g_done[tag]) continue;
        uint8_t want[4];
        for (int c = 0; c < 4; c++)
            want[c] = (uint8_t)(op->colour[c] * 255.0f + 0.5f);
        if (memmem(p, n, want, sizeof(want))) ran(tag);
    }
}

/* nothing sees a clear when the next thing drawn to its target is another clear */
static bool unseen(unsigned tag) {
    const struct ms_op *op = &g_scene.op[tag];
    if (!op->clear) return false;
    for (unsigned i = tag + 1; i < g_scene.nop; i++)
        if (g_scene.op[i].dst >= 0 && touches(&g_scene.op[i], op->dst)) return g_scene.op[i].clear;
    return false;
}

static bool submit_cl(void *ctx, const struct mf_submit_cl *s) {
    g_jobs++;
    find_clear(s);
    const struct mf_bo *bo = bo_at(s->bcl_start);
    const uint8_t *p = bo ? (const uint8_t *)bo->map + (s->bcl_start - bo->offset) : NULL;
    const uint32_t n = s->bcl_end - s->bcl_start;
    for (uint32_t i = 0; p && i + 9 <= n; i++) {
        uint16_t c[4];
        if (p[i] != 107) continue; /* CLIP_WINDOW: left, bottom, width, height */
        memcpy(c, p + i + 1, sizeof(c));
        for (unsigned tag = 0; tag < g_scene.nop; tag++) {
            const struct ms_op *op = &g_scene.op[tag];
            if (op->dst < 0 || op->clear || g_done[tag] || op->x0 != c[0] || op->y0 != c[1] ||
                op->x1 - op->x0 != c[2] || op->y1 - op->y0 != c[3])
                continue;
            ran(tag);
            break;
        }
    }
    g_off.cl_count = 0;
    return mf_offline_ops.submit_cl(ctx, s);
}

/* everything asked for so far that writes (or, with 'write', uses) the surface must have run */
static void settled(int surface, bool write, const char *what) {
    for (unsigned i = 0; i < g_scene.nop && i < g_scene.before; i++) {
        const struct ms_op *op = &g_scene.op[i];
        if (op->dst >= 0 && !g_done[i] && !unseen(i) &&
            (op->dst == surface || (write && touches(op, surface))))
            FAIL("%s of surface %d before draw %u of %u ran", what, surface, i, g_scene.nop);
    }
}

static bool submit_tfu(void *ctx, const struct mf_submit_tfu *t) {
    for (int i = 0; i < MS_TARGETS; i++)
        if (t->iia >= g_scene.bo[i]->offset && t->iia - g_scene.bo[i]->offset < g_scene.bo[i]->size)
            settled(i, false, "copy");
    g_off.tfu_count = 0;
    return mf_offline_ops.submit_tfu(ctx, t);
}

static void wrote(struct ms_scene *sc, int surface) {
    (void)sc;
    settled(surface, true, "kernel write");
}

static void sync_bo(struct ms_scene *sc, struct mf_bo *bo) {
    (void)sc;
    (void)bo;
}

int main(void) {
    static struct mf_backend_ops ops;
    ops = mf_offline_ops;
    ops.submit_cl = submit_cl;
    ops.submit_tfu = submit_tfu;
    mf_offline_init(&g_off);
    if (!mf_device_init(&g_dev, &ops, &g_off) || !mfws_init_backend(&ops, &g_off, NULL, NULL) ||
        !ms_init(&g_scene, &g_dev, 0)) {
        printf("FAIL setup\n");
        return 1;
    }
    g_scene.wrote = wrote;
    g_scene.sync = sync_bo;
    mfws_force_bin_window = 0; /* the clip windows stay where the draws put them */
    unsigned jobs[2] = {0}, folded = 0, unfolded = 0, onepass[2] = {0}, draws = 0, declined = 0;
    for (uint32_t seed = 1; seed <= 400; seed++) {
        unsigned nop[2];
        for (int merge = 0; merge < 2; merge++) {
            memset(g_done, 0, sizeof(g_done));
            g_nran = g_jobs = 0;
            const unsigned before = g_bad;
            ms_run(&g_scene, seed * 7919u, merge);
            jobs[merge] += g_jobs;
            nop[merge] = g_scene.nop;
            onepass[merge] += g_scene.onepass;
            if (merge) folded += g_scene.folded, unfolded += g_scene.unfolded;
            declined += g_scene.declined;
            draws += g_nran;
            if (g_scene.failed) FAIL("seed %u merge %d: %u passes failed", seed, merge, g_scene.failed);
            for (unsigned i = 0; i < g_scene.nop; i++)
                if (g_scene.op[i].dst >= 0 && !g_done[i] && !unseen(i))
                    FAIL("seed %u merge %d: draw %u on surface %d never ran", seed, merge, i,
                         g_scene.op[i].dst);
            for (unsigned a = 0; a < g_nran; a++)
                for (unsigned b = a + 1; b < g_nran; b++)
                    if (g_ran[a] > g_ran[b] && conflict(&g_scene.op[g_ran[a]], &g_scene.op[g_ran[b]]))
                        FAIL("seed %u merge %d: draw %u (surface %d) ran before draw %u (surface %d)", seed,
                             merge, g_ran[a], g_scene.op[g_ran[a]].dst, g_ran[b], g_scene.op[g_ran[b]].dst);
            if (g_bad > before) printf("  in seed %u merge %d (%u draws)\n", seed, merge, g_scene.nop);
        }
        if (nop[0] != nop[1]) FAIL("seed %u: %u draws, merged %u", seed, nop[0], nop[1]);
    }
    printf("merge order: %u draws (%u declined), %u jobs separate, %u merged, passes folded %u, not %u, "
           "scanout copies joined %u/%u: %s\n",
           draws, declined, jobs[0], jobs[1], folded, unfolded, onepass[0], onepass[1],
           g_bad ? "FAIL" : "PASS");
    if (!g_bad && (jobs[1] * 4 > jobs[0] * 3 || folded < unfolded || onepass[0] != onepass[1])) {
        printf("FAIL: too little was merged\n");
        return 1;
    }
    return g_bad != 0;
}
