/* gpu_cost: what one compositor render job costs on this V3D, and whether a cut-down binning frame
 * (struct mf_job.bin_window) and merged jobs (merge_sequence.h) draw the same pixels.
 *
 *   gpu_cost              the cost tables, then the comparisons
 *   gpu_cost check        the comparisons only; exit status 1 if any byte differs
 *   gpu_cost merge SEED   one merge sequence, with what differs
 *   gpu_cost words        each way of merging jobs on its own: pixels, jobs and GPU time
 *
 * It draws into its own buffers through the compositor back end (mfws), never to the display. Every job
 * runs alone; "us" is submit to retired, "bin" its binning alone, both medians. WindowServer's own jobs get
 * in between, so run it on a still desktop. Built by build_gpu_cost.sh. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "merge_sequence.h"
#include "mfv3d.h"
#include "mfv3d_iokit.h"
#include "mfws.h"

int mfws_init_backend(const struct mf_backend_ops *ops, void *backend, const char *log_path,
                      const char *cache_dir);

static struct mf_iokit g_kio;
static struct mf_device g_dev;
static char g_trace[MF_PERF_TRACE_MAX];

static struct mfws_surface surface(const struct mf_bo *bo, uint32_t w, uint32_t h, int fmt) {
    struct mfws_surface s;
    memset(&s, 0, sizeof(s));
    s.handle = bo->handle;
    s.va = bo->offset;
    s.width = w;
    s.height = h;
    s.bpp = fmt == MFWS_FMT_RGBA16F || fmt == MFWS_FMT_RGBA16F_RAW ? 8 : fmt == MFWS_FMT_R8 ? 1 : 4;
    s.pitch = w * s.bpp;
    s.len = s.pitch * h;
    s.fmt = fmt;
    s.gpu_clean = 1; /* callers sync after they write */
    s.no_post_sync = 1;
    s.normalized = 1;
    return s;
}

static struct mf_bo *buffer(uint32_t bytes) {
    struct mf_bo *bo = mf_bo_create(&g_dev, bytes, "gpu_cost");
    if (!bo || !bo->map) {
        printf("no memory for %u bytes\n", bytes);
        exit(2);
    }
    return bo;
}

struct quad {
    struct mfws_vertex v[6];
    struct mfws_draw d;
};

static void quad(struct quad *q, const struct mfws_surface *dst, float x0, float y0, float x1, float y1,
                 int op, int blend, const struct mfws_surface *t0, const struct mfws_surface *t1) {
    memset(q, 0, sizeof(*q));
    const float X[6] = {x0, x1, x0, x1, x1, x0}, Y[6] = {y0, y0, y1, y0, y1, y1};
    for (int i = 0; i < 6; i++) {
        const float u = (X[i] - x0) / (x1 - x0), v = (Y[i] - y0) / (y1 - y0);
        q->v[i] = (struct mfws_vertex){X[i], Y[i], u, v, u, v, 0.25f, 0.375f, 0.5f, 0.75f};
    }
    q->d.dst = *dst;
    q->d.op = op;
    q->d.blend = blend;
    q->d.write_mask = 15;
    q->d.clip_x1 = (int)dst->width;
    q->d.clip_y1 = (int)dst->height;
    if (t0) q->d.tex[0] = *t0, q->d.in[0] = MFWS_IN_TEX;
    if (t1) q->d.tex[1] = *t1, q->d.in[1] = MFWS_IN_AAAA;
    q->d.verts = q->v;
    q->d.count = 6;
}

static void draw(struct quad *q) {
    q->d.verts = q->v;
    if (!mfws_draw(g_kio.conn, &q->d)) {
        printf("draw declined (op %d)\n", q->d.op);
        exit(2);
    }
}

static int by_value(const void *a, const void *b) {
    const unsigned x = *(const unsigned *)a, y = *(const unsigned *)b;
    return x < y ? -1 : x > y;
}

/* One row: the quads as one job, run 15 times. */
static void cost(const char *name, struct quad *q, int n) {
    enum { RUNS = 15 };
    unsigned us[RUNS], bin[RUNS], got = 0;
    char where[64] = "";
    for (int r = 0; r < RUNS; r++) {
        (void)mf_perf_trace_take(g_trace, sizeof(g_trace));
        for (int i = 0; i < n; i++)
            draw(&q[i]);
        mfws_flush();
        (void)mf_perf_trace_take(g_trace, sizeof(g_trace));
        const char *j = strchr(g_trace, 'J'), *end = j ? strchr(j, ' ') : NULL, *colon = end;
        while (colon && colon > j && *colon != ':')
            colon--;
        if (colon && *colon == ':' && sscanf(colon, ":%u/%u", &us[got], &bin[got]) == 2) got++;
        const char *t = strstr(g_trace, "/T");
        if (t) sscanf(t + 1, "%63[^ ]", where);
    }
    if (!got) {
        printf("%-44s no timing\n", name);
        return;
    }
    qsort(us, got, sizeof(us[0]), by_value);
    qsort(bin, got, sizeof(bin[0]), by_value);
    printf("%-44s us %5u  bin %5u  %s\n", name, us[got / 2], bin[got / 2], where);
}

static uint32_t g_seed = 1;
static uint32_t rnd(uint32_t n) {
    g_seed = g_seed * 1664525u + 1013904223u;
    return (g_seed >> 8) % n;
}

static void noise(struct mf_bo *bo, bool half) {
    uint32_t s = 12345;
    for (uint32_t i = 0; i < bo->size / 4; i++) {
        s = s * 1664525u + 1013904223u;
        /* halves between 0 and 1: no NaN, which the tile buffer need not keep bit for bit */
        ((uint32_t *)bo->map)[i] = half ? (s & 0x03ff03ffu) | 0x38003800u : s;
    }
    mf_iokit_cache_sync(&g_kio, bo);
}

/* Random batches drawn twice, with and without the cut-down frame, onto the same picture. */
static int check(void) {
    enum { W = 1920, H = 1080, TW = 256, TH = 256 };
    static const int fmts[2] = {MFWS_FMT_RGBA16F, MFWS_FMT_BGRA8};
    struct mf_bo *tex = buffer(TW * TH * 4), *mask = buffer(TW * TH);
    noise(tex, false);
    noise(mask, false);
    struct mfws_surface ts = surface(tex, TW, TH, MFWS_FMT_BGRA8), ms = surface(mask, TW, TH, MFWS_FMT_R8);
    int bad = 0, windows = 0, batches = 0;
    for (int f = 0; f < 2; f++) {
        const bool half = f == 0;
        const uint32_t bytes = W * H * (half ? 8 : 4);
        struct mf_bo *out[2] = {buffer(bytes), buffer(bytes)}, *twin[2] = {NULL, NULL};
        for (int k = 0; k < 2; k++)
            noise(out[k], half);
        if (half)
            for (int k = 0; k < 2; k++) {
                twin[k] = buffer(W * H * 4);
                noise(twin[k], false);
                const struct mfws_surface a = surface(out[k], W, H, fmts[f]),
                                          b = surface(twin[k], W, H, MFWS_FMT_BGRA8);
                mfws_onepass_pair(&a, &b);
            }
        for (int batch = 0; batch < 150; batch++, batches++) {
            const uint32_t seed = rnd(1u << 24);
            int first = -1;
            for (int k = 0; k < 2; k++) {
                g_seed = seed;
                mfws_force_bin_window = k;
                const struct mfws_surface dst = surface(out[k], W, H, fmts[f]);
                const int n = 1 + (int)rnd(6), spread = rnd(3) ? 400 : 1900;
                const int cx = (int)rnd(W), cy = (int)rnd(H);
                int rects[8][4];
                (void)mf_perf_trace_take(g_trace, sizeof(g_trace));
                for (int i = 0; i < n; i++) {
                    /* fractional corners, partly outside the target */
                    const float x0 = (float)(cx + (int)rnd((uint32_t)spread) - spread / 2) + rnd(16) / 16.0f;
                    const float y0 = (float)(cy + (int)rnd((uint32_t)spread) - spread / 2) + rnd(16) / 16.0f;
                    const float w = 1.0f + rnd(300) + rnd(16) / 16.0f, h = 1.0f + rnd(200) + rnd(16) / 16.0f;
                    const int kind = (int)rnd(4);
                    ts.linear = ms.linear = (int)rnd(2);
                    struct quad q;
                    quad(&q, &dst, x0, y0, x0 + w, y0 + h,
                         kind == 0   ? MFWS_OP_COLOR
                         : kind == 3 ? MFWS_OP_MUA
                                     : MFWS_OP_IMG,
                         rnd(2) ? MFWS_BLEND_SOVER : MFWS_BLEND_NONE, kind ? &ts : NULL,
                         kind == 3 ? &ms : NULL);
                    if (rnd(3) == 0) {
                        q.d.clip_x0 = (int)(x0 + w / 4);
                        q.d.clip_y0 = (int)(y0 + h / 4);
                        q.d.clip_x1 = (int)fminf(W, x0 + w * 0.75f);
                        q.d.clip_y1 = (int)fminf(H, y0 + h * 0.75f);
                    }
                    if (rnd(4) == 0) q.v[4].x += 40.0f; /* not a rectangle */
                    draw(&q);
                    rects[i][0] = (int)fmaxf(0, x0);
                    rects[i][1] = (int)fmaxf(0, y0);
                    rects[i][2] = (int)fmaxf(0, fminf(W, x0 + w + 41));
                    rects[i][3] = (int)fmaxf(0, fminf(H, y0 + h + 1));
                }
                if (half && (batch & 1)) {
                    const struct mfws_surface src = surface(out[k], W, H, fmts[f]);
                    (void)mfws_onepass(&src, twin[k]->handle, rects, n);
                }
                mfws_flush();
                (void)mf_perf_trace_take(g_trace, sizeof(g_trace));
                const char *w = strstr(g_trace, "/w");
                unsigned ox, oy, ww, wh;
                if (k && w && sscanf(w, "/w%u,%u,%ux%u", &ox, &oy, &ww, &wh) == 4 && (ww != W || wh != H))
                    windows++;
            }
            for (int p = 0; p < (half ? 2 : 1) && first < 0; p++) {
                struct mf_bo **pair = p ? twin : out;
                mf_iokit_cache_sync(&g_kio, pair[0]);
                mf_iokit_cache_sync(&g_kio, pair[1]);
                if (!memcmp(pair[0]->map, pair[1]->map, pair[0]->size)) continue;
                const uint32_t bpp = p || !half ? 4 : 8;
                const uint8_t *a = pair[0]->map, *b = pair[1]->map;
                uint32_t i = 0, count = 0;
                for (uint32_t x = 0; x < W * H; x++)
                    if (memcmp(a + x * bpp, b + x * bpp, bpp)) {
                        if (!count++) i = x;
                    }
                printf("DIFFERS: %s batch %d (seed %u): %u pixels%s, first at %u,%u\n",
                       half ? "RGBA16F" : "BGRA8", batch, seed, count, p ? " of the BGRA copy" : "", i % W,
                       i / W);
                first = (int)i;
                memcpy(pair[1]->map, pair[0]->map, pair[0]->size); /* one report per cause */
                mf_iokit_cache_sync(&g_kio, pair[1]);
            }
            bad += first >= 0;
        }
        for (int k = 0; k < 2; k++) {
            if (twin[k]) mfws_onepass_forget(twin[k]->handle);
            mf_bo_destroy(&g_dev, out[k]);
            if (twin[k]) mf_bo_destroy(&g_dev, twin[k]);
        }
    }
    mfws_force_bin_window = -1;
    printf("bin window check: %d batches, %d with a smaller frame, %d differ: %s\n", batches, windows, bad,
           !bad && windows > 50 ? "PASS" : "FAIL");
    return bad || windows <= 50;
}

/* The jobs in the trace so far, and their time. Passes of the other engine count as well: folded, their time
 * is in the compositor's job, so it must not be missing when they run alone. */
static unsigned g_jobs, g_job_us;
static bool submit_pass(struct ms_scene *sc, const struct mf_submit_cl *sub) {
    (void)sc;
    bool post = false;
    const uint64_t seq = mf_iokit_submit_cl_async(&g_kio, sub, &post);
    if (!seq || !mf_iokit_wait_seqno(&g_kio, seq)) return false;
    g_jobs++;
    g_job_us += g_kio.census_us;
    return true;
}
static void count_jobs(struct ms_scene *sc) {
    (void)sc;
    (void)mf_perf_trace_take(g_trace, sizeof(g_trace));
    char *save = NULL;
    for (char *e = strtok_r(g_trace, " ", &save); e; e = strtok_r(NULL, " ", &save)) {
        const char *colon = strrchr(e, ':');
        if (e[0] != 'J' || !colon) continue;
        g_jobs++;
        g_job_us += (unsigned)atoi(colon + 1);
    }
}

static void kernel_wrote(struct ms_scene *sc, int surface) {
    struct mf_bo *bo = sc->bo[surface];
    mf_iokit_cache_sync(&g_kio, bo);
    const bool half = sc->s[surface].bpp == 8;
    for (uint32_t i = 0; i < bo->size / 4; i += 1 + ms_rnd(sc, 7)) {
        const uint32_t v = ms_rnd(sc, 1u << 24) * 257u;
        ((uint32_t *)bo->map)[i] = half ? (v & 0x03ff03ffu) | 0x38003800u : v;
    }
    mf_iokit_cache_sync(&g_kio, bo);
    sc->s[surface].gen++;
}

static void sync_verts(struct ms_scene *sc, struct mf_bo *bo) {
    (void)sc;
    mf_iokit_cache_sync(&g_kio, bo);
}

/* what of 'b' is not in 'a' */
static bool same_bytes(const char *what, uint32_t seed, const struct mfws_surface *s, struct mf_bo *a,
                       struct mf_bo *b) {
    mf_iokit_cache_sync(&g_kio, a);
    mf_iokit_cache_sync(&g_kio, b);
    if (!memcmp(a->map, b->map, a->size)) return true;
    uint32_t count = 0, x0 = ~0u, y0 = ~0u, x1 = 0, y1 = 0;
    for (uint32_t p = 0; p < s->width * s->height; p++) {
        if (!memcmp((uint8_t *)a->map + p * s->bpp, (uint8_t *)b->map + p * s->bpp, s->bpp)) continue;
        const uint32_t x = p % s->width, y = p / s->width;
        count++;
        x0 = x < x0 ? x : x0, y0 = y < y0 ? y : y0;
        x1 = x > x1 ? x : x1, y1 = y > y1 ? y : y1;
    }
    if (what)
        printf("DIFFERS: %s seed %u (%ux%u): %u pixels in %u,%u-%u,%u\n", what, seed, s->width, s->height,
               count, x0, y0, x1, y1);
    return false;
}

static struct ms_scene g_sc[2];
static struct mf_bo *g_ref;
static bool scenes(void) {
    if (g_ref) return true;
    for (int k = 0; k < 2; k++) {
        if (!ms_init(&g_sc[k], &g_dev, g_kio.conn)) return false;
        g_sc[k].wrote = kernel_wrote;
        g_sc[k].sync = sync_verts;
        g_sc[k].step = count_jobs;
        g_sc[k].submit = submit_pass;
        for (int i = 0; i < MS_SURFACES; i++)
            noise(g_sc[k].bo[i], g_sc[k].s[i].bpp == 8);
    }
    return (g_ref = buffer(1920 * 1080 * 4)) != NULL;
}

/* The scanout copy against a conversion of the finished picture in one job of its own. */
static bool copy_is_picture(struct ms_scene *sc, const char *what, uint32_t seed) {
    const struct mfws_surface ref = surface(g_ref, 1920, 1080, MFWS_FMT_BGRA8);
    int all[1][4] = {{0, 0, 1920, 1080}};
    mfws_force_merge = 0;
    mfws_onepass_pair(&sc->s[MS_MAIN], &ref);
    const bool ok = ms_convert(sc, &ref, all, 1);
    mfws_flush();
    mfws_onepass_forget(ref.handle);
    mfws_force_merge = -1;
    (void)mf_perf_trace_take(g_trace, sizeof(g_trace));
    return ok && same_bytes(what, seed, &sc->s[MS_TWIN], g_ref, sc->bo[MS_TWIN]);
}

/* Random frames drawn twice from the same pictures: every pass and target change as its own job, and merged in
 * the way 'mode' says. Every target must hold the same bytes, and the scanout copy must be the picture. */
static int check_merge(uint32_t first, uint32_t last, int mode, const char *name) {
    static const char *const target[MS_TARGETS] = {"picture", "offscreen 1", "offscreen 2", "offscreen 3",
                                                   "scanout copy"};
    unsigned jobs[2] = {0}, us[2] = {0}, folded = 0, bad = 0, frames = 0, other = 0, whole = 0;
    if (!scenes()) {
        puts("merge check: no memory");
        return 1;
    }
    for (uint32_t seed = first; seed <= last; seed++, frames++) {
        bool differs = false;
        for (int k = 0; k < 2; k++) {
            struct ms_scene *sc = &g_sc[k];
            count_jobs(sc);
            g_jobs = g_job_us = 0;
            ms_run(sc, seed * 7919u, k ? mode : MS_SEPARATE);
            jobs[k] += g_jobs;
            us[k] += g_job_us;
            if (sc->failed || sc->declined) {
                printf("%s seed %u, %s: %u passes failed, %u draws declined\n", name, seed,
                       k ? "merged" : "separate", sc->failed, sc->declined);
                other++;
            }
            if (sc->whole) {
                whole++;
                differs |= !copy_is_picture(sc,
                                            k ? "merged scanout copy against its picture"
                                              : "separate scanout copy against its picture",
                                            seed);
            }
        }
        folded += g_sc[1].folded;
        if (g_sc[0].onepass != g_sc[1].onepass || g_sc[0].nop != g_sc[1].nop) other++;
        for (int i = 0; i < MS_TARGETS; i++) {
            char what[80];
            snprintf(what, sizeof(what), "%s, %s", name, target[i]);
            struct mf_bo *a = g_sc[0].bo[i], *b = g_sc[1].bo[i];
            if (same_bytes(what, seed, &g_sc[0].s[i], a, b)) continue;
            differs = true;
            memcpy(b->map, a->map, a->size); /* one report per cause */
            mf_iokit_cache_sync(&g_kio, b);
        }
        bad += differs;
    }
    const bool pass = !bad && !other && (mode != MS_ALL || (folded && jobs[1] < jobs[0]));
    printf(
        "%s check: %u frames, %u jobs %u us separate, %u jobs %u us merged (%+.1f%% time), %u passes folded, "
        "%u copies against the picture, %u frames differ, %u other errors: %s\n",
        name, frames, jobs[0], us[0], jobs[1], us[1], us[0] ? 100.0 * us[1] / us[0] - 100.0 : 0.0, folded,
        whole, bad, other, pass ? "PASS" : "FAIL");
    return !pass;
}

/* The comparison must notice an error: passes that do not report what they drew leave old pixels in the copy. */
static int check_control(void) {
    struct ms_scene *sc = &g_sc[1];
    unsigned caught = 0;
    sc->lose_damage = true;
    for (uint32_t seed = 1001; seed <= 1019; seed += 2) {
        ms_run(sc, seed * 7919u, MS_ALL);
        caught += !copy_is_picture(sc, NULL, seed);
    }
    sc->lose_damage = false;
    printf("control check: lost damage noticed in %u of 10 frames: %s\n", caught,
           caught >= 5 ? "PASS" : "FAIL");
    return caught < 5;
}

static int words(void) {
    static const char *const name[MS_MODES] = {[MS_ALL] = "all",
                                               [MS_AIRFOLD] = "airfold",
                                               [MS_OFFREORDER] = "offreorder",
                                               [MS_COPYSTORE] = "copystore",
                                               [MS_BIGBATCH] = "bigbatch",
                                               [MS_AIRWIN] = "airwin"};
    int bad = 0;
    for (int m = MS_AIRFOLD; m < MS_MODES; m++)
        bad |= check_merge(1, 25, m, name[m]);
    return check_merge(1, 25, MS_ALL, name[MS_ALL]) | bad;
}

static void tables(void) {
    char name[80];
    struct quad q[64];
    struct mf_bo *big = buffer(1920 * 1080 * 8), *tex8 = buffer(1920 * 1080 * 4),
                 *tex16 = buffer(1920 * 1080 * 8);
    noise(big, true);
    noise(tex8, false);
    noise(tex16, true);
    puts("-- a 64x64 square on targets of different height (the frame's tiles; window = frame cut down)");
    static const uint32_t heights[] = {64, 128, 256, 512, 1080};
    for (int win = 0; win < 2; win++)
        for (int i = 0; i < 5; i++) {
            const struct mfws_surface s = surface(big, 1920, heights[i], MFWS_FMT_RGBA16F);
            mfws_force_bin_window = win;
            quad(&q[0], &s, 0, 0, 64, 64, MFWS_OP_COLOR, MFWS_BLEND_SOVER, NULL, NULL);
            snprintf(name, sizeof(name), "1920x%u RGBA16F%s", heights[i], win ? " window" : "");
            cost(name, q, 1);
        }
    puts("-- area on a 1920x1080 target (load + store; 'over' is opaque, so it is not loaded)");
    static const int area[][2] = {{128, 128}, {512, 256}, {960, 540}, {1280, 720}, {1920, 1080}};
    for (int f = 0; f < 2; f++) {
        const int fmt = f ? MFWS_FMT_BGRA8 : MFWS_FMT_RGBA16F;
        const struct mfws_surface s = surface(big, 1920, 1080, fmt);
        for (int over = 0; over < 2; over++)
            for (int i = 0; i < 5; i++) {
                mfws_force_bin_window = 0;
                quad(&q[0], &s, 0, 0, (float)area[i][0], (float)area[i][1], MFWS_OP_COLOR,
                     over ? MFWS_BLEND_NONE : MFWS_BLEND_SOVER, NULL, NULL);
                snprintf(name, sizeof(name), "%s %dx%d%s", f ? "BGRA8" : "RGBA16F", area[i][0], area[i][1],
                         over ? " over" : "");
                cost(name, q, 1);
            }
    }
    puts("-- 1280x720 of shading on RGBA16F, and the same in one job n times (the difference is shading)");
    const struct mfws_surface s = surface(big, 1920, 1080, MFWS_FMT_RGBA16F);
    struct mfws_surface t8 = surface(tex8, 1280, 720, MFWS_FMT_BGRA8),
                        t16 = surface(tex16, 1280, 720, MFWS_FMT_RGBA16F_RAW),
                        a8 = surface(tex8, 1280, 720, MFWS_FMT_R8);
    static const char *const what[] = {"colour",     "colour src-over",
                                       "image 8888", "image 8888 linear",
                                       "image half", "image x mask src-over"};
    for (int k = 0; k < 6; k++)
        for (int n = 1; n <= 4; n += 3) {
            t8.linear = k == 3;
            for (int i = 0; i < n; i++)
                quad(&q[i], &s, 0, 0, 1280, 720,
                     k < 2    ? MFWS_OP_COLOR
                     : k == 5 ? MFWS_OP_MUA
                              : MFWS_OP_IMG,
                     k == 1 || k == 5 ? MFWS_BLEND_SOVER : MFWS_BLEND_NONE,
                     k < 2    ? NULL
                     : k == 4 ? &t16
                              : &t8,
                     k == 5 ? &a8 : NULL);
            snprintf(name, sizeof(name), "%s x%d", what[k], n);
            cost(name, q, n);
        }
    puts("-- 60 small squares: one job, and the binning cost of draws");
    for (int i = 0; i < 60; i++)
        quad(&q[i], &s, (float)(i % 10 * 120), (float)(i / 10 * 120), (float)(i % 10 * 120 + 48),
             (float)(i / 10 * 120 + 48), MFWS_OP_COLOR, MFWS_BLEND_SOVER, NULL, NULL);
    cost("60 squares", q, 60);
    mfws_force_bin_window = -1;
    mf_bo_destroy(&g_dev, big);
    mf_bo_destroy(&g_dev, tex8);
    mf_bo_destroy(&g_dev, tex16);
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (!mf_iokit_open(&g_kio, stdout) || !mf_device_init(&g_dev, &mf_iokit_ops, &g_kio) ||
        !mfws_init_backend(&mf_iokit_ops, &g_kio, NULL, NULL)) {
        printf("no V3D\n");
        return 2;
    }
    mf_perf_set_tracing(true);
    if (argc > 2 && !strcmp(argv[1], "merge")) {
        const uint32_t seed = (uint32_t)strtoul(argv[2], NULL, 0);
        return check_merge(seed, seed, MS_ALL, "merge");
    }
    if (argc > 1 && !strcmp(argv[1], "words")) return words();
    if (argc < 2 || strcmp(argv[1], "check")) tables();
    const int window = check();
    const int merge = check_merge(1, 200, MS_ALL, "merge");
    return check_control() | merge | window;
}
