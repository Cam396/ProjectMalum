/* The order of merged compositor jobs, without a GPU: tests/pi/merge_sequence.h frames run on a
 * recording back end. Every draw is found again in the command lists by its clip window, and two that
 * touch the same memory (one of them writing) must be there in the order they were asked for. */
#include "../pi/merge_sequence.h"

#include "mfv3d_offline.h"
#define __gen_user_data void
#define __gen_address_type uint32_t
#define __gen_address_offset(reloc) (*(reloc))
#define __gen_emit_reloc(cl, reloc)
#define __gen_unpack_address(cl, s, e) (__gen_unpack_uint(cl, s, e) << (31 - (e - s)))
#define V3D_VERSION 71
#include "broadcom/cle/v3dx_pack.h"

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

/* A model of what the jobs do to the display's picture and to its scanout copy: every pixel holds a number that
 * each draw on it changes, and the render lists say which supertiles a job loads and stores. */
#define W 1920
#define H 1080
static uint32_t g_main[2][W * H], g_twin[2][W * H];
static int g_mode;
static bool g_unstored[W * H]; /* drawn on by the job at hand */
static int g_nunstored;
static struct {
    unsigned jobs;              /* on the picture */
    uint64_t load, store, twin; /* pixels */
} g_traffic[2];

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
    const struct ms_op *op = &g_scene.op[tag];
    g_done[tag] = true;
    for (int y = op->in.y0; op->dst == MS_MAIN && y < op->in.y1; y++)
        for (int x = op->in.x0; x < op->in.x1; x++) {
            uint32_t *v = &g_main[g_mode][y * W + x];
            *v = (*v ^ (tag + 1)) * 0x9e3779b1u + 0x7f4a7c15u;
            g_nunstored += !g_unstored[y * W + x];
            g_unstored[y * W + x] = true;
        }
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

/* the length of a render list packet, 0: not one of these */
static uint32_t packet_length(uint8_t op) {
#define P(n)                                                                                                 \
    case V3D71_##n##_opcode:                                                                                 \
        return V3D71_##n##_length
    switch (op) {
        P(TILE_RENDERING_MODE_CFG_COMMON);
        P(MULTICORE_RENDERING_TILE_LIST_SET_BASE);
        P(MULTICORE_RENDERING_SUPERTILE_CFG);
        P(TILE_LIST_INITIAL_BLOCK_SIZE);
        P(START_ADDRESS_OF_GENERIC_TILE_LIST);
        P(SUPERTILE_COORDINATES);
        P(TILE_COORDINATES);
        P(TILE_COORDINATES_IMPLICIT);
        P(LOAD_TILE_BUFFER_GENERAL);
        P(STORE_TILE_BUFFER_GENERAL);
        P(CLEAR_RENDER_TARGETS);
        P(END_OF_LOADS);
        P(END_OF_TILE_MARKER);
        P(END_OF_RENDERING);
        P(FLUSH_VCD_CACHE);
        P(PRIM_LIST_FORMAT);
        P(SET_INSTANCEID);
        P(BRANCH_TO_IMPLICIT_TILE_LIST);
        P(RETURN_FROM_SUB_LIST);
    }
#undef P
    return 0;
}

static uint32_t word(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

/* after its draws: the supertiles a job loads and stores */
static void render(const struct mf_submit_cl *s) {
    const struct mf_bo *bo = bo_at(s->rcl_start);
    const uint8_t *p = bo ? (const uint8_t *)bo->map + (s->rcl_start - bo->offset) : NULL;
    const uint32_t n = s->rcl_end - s->rcl_start;
    const uint32_t picture = (uint32_t)g_scene.bo[MS_MAIN]->offset,
                   twin = (uint32_t)g_scene.bo[MS_TWIN]->offset;
    bool load = false, store = false, copy = false, any = false;
    uint32_t sw = 0, sh = 0, tile_w = 0, tile_h = 0;
    for (uint32_t i = 0, len; p && i < n; i += len) {
        if (!(len = packet_length(p[i]))) {
            FAIL("render list: opcode %u", p[i]);
            return;
        }
        if (p[i] == V3D71_TILE_RENDERING_MODE_CFG_COMMON_opcode && (p[i + 1] & 7) == 0) {
            struct V3D71_TILE_RENDERING_MODE_CFG_COMMON c;
            V3D71_TILE_RENDERING_MODE_CFG_COMMON_unpack(p + i, &c);
            tile_w = 8u << c.log2_tile_width, tile_h = 8u << c.log2_tile_height;
        } else if (p[i] == V3D71_MULTICORE_RENDERING_SUPERTILE_CFG_opcode) {
            struct V3D71_MULTICORE_RENDERING_SUPERTILE_CFG c;
            V3D71_MULTICORE_RENDERING_SUPERTILE_CFG_unpack(p + i, &c);
            sw = c.supertile_width_in_tiles * tile_w, sh = c.supertile_height_in_tiles * tile_h;
        } else if (p[i] == V3D71_START_ADDRESS_OF_GENERIC_TILE_LIST_opcode) {
            const struct mf_bo *g = bo_at(word(p + i + 1));
            const uint8_t *q = (const uint8_t *)g->map + (word(p + i + 1) - g->offset);
            load = store = copy = false;
            for (uint32_t k = 0, l; q[k] != V3D71_RETURN_FROM_SUB_LIST_opcode; k += l) {
                if (!(l = packet_length(q[k]))) {
                    FAIL("tile list: opcode %u", q[k]);
                    return;
                }
                /* the address is the last field of both */
                const uint32_t at = l > 4 ? word(q + k + l - 4) : 0;
                load |= q[k] == V3D71_LOAD_TILE_BUFFER_GENERAL_opcode && at == picture;
                store |= q[k] == V3D71_STORE_TILE_BUFFER_GENERAL_opcode && at == picture;
                copy |= q[k] == V3D71_STORE_TILE_BUFFER_GENERAL_opcode && at == twin;
            }
            any |= load || store;
        } else if (p[i] == V3D71_SUPERTILE_COORDINATES_opcode) {
            const uint32_t x0 = p[i + 1] * sw, y0 = p[i + 2] * sh;
            const uint32_t x1 = x0 + sw < W ? x0 + sw : W, y1 = y0 + sh < H ? y0 + sh : H;
            if (!(load || store || copy)) continue;
            const uint64_t px = (uint64_t)(x1 - x0) * (y1 - y0);
            g_traffic[g_mode].load += load * px;
            g_traffic[g_mode].store += store * px;
            g_traffic[g_mode].twin += copy * px;
            for (uint32_t y = y0; store && g_nunstored && y < y1; y++)
                for (uint32_t x = x0; x < x1; x++) {
                    g_nunstored -= g_unstored[y * W + x];
                    g_unstored[y * W + x] = false;
                }
            for (uint32_t y = y0; copy && y < y1; y++)
                memcpy(&g_twin[g_mode][y * W + x0], &g_main[g_mode][y * W + x0], (x1 - x0) * 4);
        }
    }
    g_traffic[g_mode].jobs += any;
    if (g_nunstored) {
        FAIL("a job does not store %d pixels it draws on", g_nunstored);
        memset(g_unstored, 0, sizeof(g_unstored));
        g_nunstored = 0;
    }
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
    render(s);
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
    settled(surface, true, "kernel write");
    /* the numbers gpu_cost's version takes, so that a seed is the same frame there */
    for (uint32_t i = 0; i < sc->bo[surface]->size / 4; i += 1 + ms_rnd(sc, 7))
        (void)ms_rnd(sc, 1u << 24);
}

static bool submit_pass(struct ms_scene *sc, const struct mf_submit_cl *s) {
    return sc->dev->ops->submit_cl(sc->dev->backend, s);
}

/* pixels of the scanout copy that are not the picture's */
static uint32_t stale(int mode) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < W * H; i++)
        n += g_twin[mode][i] != g_main[mode][i];
    return n;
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
    g_scene.submit = submit_pass;
    for (uint32_t i = 0; i < W * H; i++)
        g_main[0][i] = g_main[1][i] = i, g_twin[0][i] = g_twin[1][i] = ~i;
    mfws_force_bin_window = 0; /* the clip windows stay where the draws put them */
    unsigned jobs[2] = {0}, folded = 0, unfolded = 0, onepass[2] = {0}, draws = 0, declined = 0;
    const uint32_t sid = g_scene.sid;
    for (uint32_t seed = 1; seed <= 400; seed++) {
        unsigned nop[2];
        for (int k = 0; k < 2; k++) {
            /* everything merged, and in every fourth frame one of the ways alone */
            const int merge = !k ? MS_SEPARATE : seed % 4 ? MS_ALL : MS_AIRFOLD + (int)(seed / 4 % 5);
            memset(g_done, 0, sizeof(g_done));
            g_nran = g_jobs = 0;
            g_mode = k;
            g_scene.sid = sid + (uint32_t)k;
            const unsigned before = g_bad;
            ms_run(&g_scene, seed * 7919u, merge);
            jobs[k] += g_jobs;
            nop[k] = g_scene.nop;
            onepass[k] += g_scene.onepass;
            if (merge == MS_ALL) folded += g_scene.folded, unfolded += g_scene.unfolded;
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
            if (g_scene.whole && stale(k))
                FAIL("seed %u merge %d: %u pixels of the scanout copy are old", seed, merge, stale(k));
            if (g_bad > before) printf("  in seed %u merge %d (%u draws)\n", seed, merge, g_scene.nop);
        }
        if (nop[0] != nop[1]) FAIL("seed %u: %u draws, merged %u", seed, nop[0], nop[1]);
        if (memcmp(g_main[0], g_main[1], sizeof(g_main[0]))) FAIL("seed %u: the picture differs", seed);
        if (memcmp(g_twin[0], g_twin[1], sizeof(g_twin[0]))) FAIL("seed %u: the scanout copy differs", seed);
    }
    for (int k = 0; k < 2; k++)
        printf("%s: %u jobs, %u of them on the picture; Mpx loaded %.0f, stored %.0f, copied %.0f\n",
               k ? "merged  " : "separate", jobs[k], g_traffic[k].jobs, (double)g_traffic[k].load / 1e6,
               (double)g_traffic[k].store / 1e6, (double)g_traffic[k].twin / 1e6);
    /* the check notices passes that do not report what they drew */
    unsigned caught = 0;
    g_scene.lose_damage = true;
    for (uint32_t seed = 401; seed <= 419; seed += 2) {
        memset(g_done, 0, sizeof(g_done));
        g_nran = 0;
        ms_run(&g_scene, seed * 7919u, MS_ALL);
        caught += stale(1) != 0;
    }
    if (caught < 5) FAIL("lost damage was noticed in %u of 10 frames", caught);
    printf("merge order: %u draws (%u declined), %u jobs separate, %u merged, passes folded %u, not %u, "
           "scanout copies joined %u/%u, lost damage noticed %u/10: %s\n",
           draws, declined, jobs[0], jobs[1], folded, unfolded, onepass[0], onepass[1], caught,
           g_bad ? "FAIL" : "PASS");
    if (!g_bad && (jobs[1] * 4 > jobs[0] * 3 || folded < unfolded || onepass[0] != onepass[1])) {
        printf("FAIL: too little was merged\n");
        return 1;
    }
    return g_bad != 0;
}
