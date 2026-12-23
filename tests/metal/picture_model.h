/* A model of V3D for tests of the order of render jobs and texture copies: it runs the submitted lists,
 * and a pixel becomes a hash of what was there and of everything the draw is made of (state, shader,
 * uniforms, vertices, and the whole of each texture as its copy holds it). A lost load or store, a stale
 * copy or two draws in the wrong order leaves other bytes in memory. It does not rasterise: a draw covers
 * its clip window. Addresses count as what they point to, so runs with other allocations compare equal.
 *
 * The includer defines pm_at: the memory at a GPU address, the bytes from there to the end of its
 * allocation, and the allocation's own address (NULL: none). */
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#define __gen_user_data void
#define __gen_address_type uint32_t
#define __gen_address_offset(reloc) (*(reloc))
#define __gen_emit_reloc(cl, reloc)
#define __gen_unpack_address(cl, s, e) (__gen_unpack_uint(cl, s, e) << (31 - (e - s)))
#ifndef V3D_VERSION
#define V3D_VERSION 71
#endif
#include "broadcom/cle/v3dx_pack.h"
#include "broadcom/common/v3d_tfu.h"

static uint8_t *pm_at(uint32_t va, uint32_t *left, uint32_t *base);

/* Only every PM_STEP-th pixel of every PM_STEP-th row is followed (1: all of them). */
#ifndef PM_STEP
#define PM_STEP 1
#endif
static inline uint32_t pm_first_x(uint32_t y) {
    return (y / PM_STEP) % PM_STEP;
}

static struct pm_stats {
    uint64_t jobs, copies, draws, load_bytes, store_bytes, tiled_bytes, copy_bytes;
    uint64_t unknown_textures, errors;
} pm;
static char pm_why[160];
#define PM_BAD(...)                                                                                          \
    do {                                                                                                     \
        if (!pm.errors++) snprintf(pm_why, sizeof(pm_why), __VA_ARGS__);                                     \
    } while (0)

/* PM_TRACE: a FILE * the parts of each draw's hash go to, for finding which part differs */
#ifdef PM_TRACE
#define PM_LOG(...) (PM_TRACE ? (void)fprintf(PM_TRACE, __VA_ARGS__) : (void)0)
#else
#define PM_LOG(...) ((void)0)
#endif

static inline uint64_t pm_mix(uint64_t h, uint64_t v) {
    h = (h ^ v) * 0x9e3779b97f4a7c15ull;
    return h ^ (h >> 29);
}
static uint64_t pm_hash(uint64_t h, const void *p, size_t n) {
    const uint8_t *b = p;
    for (; n >= 8; b += 8, n -= 8) {
        uint64_t v;
        memcpy(&v, b, 8);
        h = pm_mix(h, v);
    }
    uint64_t v = n;
    memcpy((uint8_t *)&v + 1, b, n > 7 ? 7 : n);
    return pm_mix(h, v);
}
static uint32_t pm_word(const uint8_t *p) {
    uint32_t v;
    memcpy(&v, p, 4);
    return v;
}
static uint64_t pm_keep(uint64_t v, uint32_t cpp) {
    return cpp >= 8 ? v : v & ((1ull << (8 * cpp)) - 1);
}
static uint64_t pm_read(const uint8_t *p, uint32_t cpp) {
    uint64_t v = 0;
    memcpy(&v, p, cpp < 8 ? cpp : 8);
    return v;
}

/* ---- textures: the tiled images copies and tile stores made ---- */
enum { PM_IMAGES = 1 << 14 };
static struct pm_image {
    uint32_t va, w, h, cpp;
    uint64_t hash;
} pm_image[PM_IMAGES];
static struct pm_image *pm_image_at(uint32_t va, bool add) {
    uint32_t i = (va >> 6) * 0x9e3779b1u >> 18;
    for (uint32_t n = 0; n < PM_IMAGES; n++, i = (i + 1) % PM_IMAGES) {
        if (pm_image[i].va == va) return &pm_image[i];
        if (!pm_image[i].va) {
            if (!add) return NULL;
            pm_image[i].va = va;
            return &pm_image[i];
        }
    }
    PM_BAD("too many images");
    return NULL;
}
static void pm_set_image(uint32_t va, uint32_t w, uint32_t h, uint32_t cpp, uint64_t hash) {
    struct pm_image *m = pm_image_at(va, true);
    if (m) *m = (struct pm_image){va, w, h, cpp, hash};
}
static uint64_t pm_raster_hash(uint32_t va, uint32_t stride, uint32_t w, uint32_t h, uint32_t cpp) {
    uint32_t left, base;
    const uint8_t *p = pm_at(va, &left, &base);
    if (!p || !h || (uint64_t)(h - 1) * stride + (uint64_t)w * cpp > left) {
        PM_BAD("copy source 0x%x %ux%u outside its memory", va, w, h);
        return 0;
    }
    uint64_t hash = pm_mix(w, h);
    for (uint32_t y = 0; y < h; y += PM_STEP)
        for (uint32_t x = pm_first_x(y); x < w; x += PM_STEP)
            hash = pm_mix(hash, pm_read(p + (size_t)y * stride + x * cpp, cpp));
    return hash;
}

static void pm_tfu(uint32_t icfg, uint32_t iia, uint32_t iis, uint32_t ios, uint32_t ioa, uint32_t ioc) {
    uint32_t cpp = 4;
    switch ((icfg >> V3D71_TFU_ICFG_OTYPE_SHIFT) & 0x7f) {
    case TEXTURE_DATA_FORMAT_R8:
        cpp = 1;
        break;
    case TEXTURE_DATA_FORMAT_R16F:
        cpp = 2;
        break;
    case TEXTURE_DATA_FORMAT_RGBA8:
    case TEXTURE_DATA_FORMAT_RGBA8UI:
        break;
    case TEXTURE_DATA_FORMAT_RGBA16F:
        cpp = 8;
        break;
    case TEXTURE_DATA_FORMAT_RGBA32F:
        cpp = 16;
        break;
    default:
        PM_BAD("copy type 0x%x", icfg);
    }
    const uint32_t w = ios & 0xffff, h = ios >> 16;
    pm.copies++;
    PM_LOG("T %ux%u 0x%x -> 0x%x is %016llx\n", w, h, iia, ioa,
           (unsigned long long)pm_raster_hash(iia, iis * cpp, w, h, cpp));
    pm.copy_bytes += (uint64_t)w * h * cpp;
    if (!((ioc >> 12) & 7)) { /* from raster to raster: the blit encoder's copies */
        const uint32_t row = (ioc >> 16) * cpp;
        uint32_t left, base, room;
        const uint8_t *from = pm_at(iia, &left, &base);
        uint8_t *to = pm_at(ioa, &room, &base);
        if (!from || !to || !h || (uint64_t)(h - 1) * iis * cpp + w * cpp > left ||
            (uint64_t)(h - 1) * row + w * cpp > room)
            PM_BAD("copy 0x%x to 0x%x", iia, ioa);
        else
            for (uint32_t y = 0; y < h; y++)
                memmove(to + (size_t)y * row, from + (size_t)y * iis * cpp, w * cpp);
        return;
    }
    pm_set_image(ioa, w, h, cpp, pm_raster_hash(iia, iis * cpp, w, h, cpp));
}

/* ---- draws ---- */
static uint32_t pm_length(uint8_t op) {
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
        P(NUMBER_OF_LAYERS);
        P(TILE_BINNING_MODE_CFG);
        P(START_TILE_BINNING);
        P(FLUSH);
        P(OCCLUSION_QUERY_COUNTER);
        P(BASE_VERTEX_BASE_INSTANCE);
        P(BLEND_CFG);
        P(BLEND_CONSTANT_COLOR);
        P(BLEND_ENABLES);
        P(CENTROID_FLAGS);
        P(CFG_BITS);
        P(CLIPPER_XY_SCALING);
        P(CLIPPER_Z_MIN_MAX_CLIPPING_PLANES);
        P(CLIPPER_Z_SCALE_AND_OFFSET);
        P(CLIP_WINDOW);
        P(COLOR_WRITE_MASKS);
        P(DEPTH_BOUNDS_TEST_LIMITS);
        P(DEPTH_OFFSET);
        P(FLAT_SHADE_FLAGS);
        P(GL_SHADER_STATE);
        P(GL_SHADER_STATE_INCLUDING_GS);
        P(INDEX_BUFFER_SETUP);
        P(INDEXED_INSTANCED_PRIM_LIST);
        P(INDEXED_PRIM_LIST);
        P(LINE_WIDTH);
        P(NON_PERSPECTIVE_FLAGS);
        P(POINT_SIZE);
        P(SAMPLE_STATE);
        P(STENCIL_CFG);
        P(VCM_CACHE_SIZE);
        P(VERTEX_ARRAY_INSTANCED_PRIMS);
        P(VERTEX_ARRAY_PRIMS);
        P(VIEWPORT_OFFSET);
        P(ZERO_ALL_CENTROID_FLAGS);
        P(ZERO_ALL_FLAT_SHADE_FLAGS);
        P(ZERO_ALL_NON_PERSPECTIVE_FLAGS);
    }
#undef P
    return 0;
}

/* What a buffer binding points at: its first bytes. How many a shader reads is not known here, and what
 * follows in a buffer that is filled piece by piece belongs to somebody else. */
static uint32_t pm_point = 32;
static uint64_t pm_ptrs; /* attribute slots taken for a left-over address */
static uint64_t pm_pointed(uint64_t h, uint32_t va) {
    uint32_t left, base;
    const uint8_t *p = pm_at(va, &left, &base);
    const uint32_t n = pm_point;
    return p ? pm_hash(h, p, n < left ? n : left) : pm_mix(h, va);
}

/* The uniforms at [from, to): numbers count as they are, addresses as what they point to. Those into
 * the list itself are pairs of texture and sampler states, the lowest one a texture. */
static uint64_t pm_uniforms(uint64_t h, uint32_t from, uint32_t to, uint32_t list, uint32_t first_state) {
    uint32_t left, base;
    const uint8_t *p = pm_at(from, &left, &base);
    if (!p || to < from || to - from > left || to - from > 65536) {
        PM_BAD("uniforms 0x%x..0x%x", from, to);
        return h;
    }
    for (uint32_t i = 0; i + 4 <= to - from; i += 4) {
        const uint32_t w = pm_word(p + i);
        uint32_t l, b;
        const uint8_t *q = w >= 0x100000 ? pm_at(w, &l, &b) : NULL;
        if (!q) {
            h = pm_mix(h, w);
            PM_LOG(" n%x", w);
        } else if (b != list) {
            h = pm_pointed(h, w);
            PM_LOG(" p+%x/%x[", w - b, l);
            for (uint32_t k = 0; k < pm_point && k + 4 <= l; k += 4)
                PM_LOG("%x ", pm_word(q + k));
            PM_LOG("]");
        } else if (((w & ~31u) - first_state) / 32 % 2 == 0) {
            struct V3D71_TEXTURE_SHADER_STATE t;
            memset(&t, 0, sizeof(t));
            V3D71_TEXTURE_SHADER_STATE_unpack(q - (w & 31), &t);
            const struct pm_image *m = pm_image_at(t.texture_base_pointer & ~63u, false);
            if (!m || m->w != t.image_width || m->h != t.image_height) {
                if (!pm.unknown_textures++)
                    snprintf(pm_why, sizeof(pm_why),
                             "no copy made of a %ux%u texture type %u at 0x%x (%s %ux%u)", t.image_width,
                             t.image_height, t.texture_type, t.texture_base_pointer, m ? "made:" : "none",
                             m ? m->w : 0, m ? m->h : 0);
                PM_LOG(" tex unknown");
                h = pm_mix(h, 0xdead);
            } else {
                h = pm_mix(h, m->hash);
                PM_LOG(" tex %ux%u@%x %016llx", m->w, m->h, m->va, (unsigned long long)m->hash);
            }
            h = pm_mix(h, t.image_width | (uint64_t)t.image_height << 16 | (uint64_t)t.texture_type << 32);
            h = pm_mix(h, t.swizzle_r | t.swizzle_g << 4 | t.swizzle_b << 8 | t.swizzle_a << 12 |
                              (uint64_t)t.r_b_swap << 16 | (uint64_t)t.transfer_func << 20 |
                              (uint64_t)t.max_level << 32);
            h = pm_mix(h, w & 31);
            PM_LOG(" state%ux%u,t%u,s%u%u%u%u,r%u,f%u,l%u+%u", t.image_width, t.image_height, t.texture_type,
                   t.swizzle_r, t.swizzle_g, t.swizzle_b, t.swizzle_a, t.r_b_swap, t.transfer_func,
                   t.max_level, w & 31);
        } else {
            h = pm_hash(pm_mix(h, w & 31), q - (w & 31), V3D71_SAMPLER_STATE_length);
            PM_LOG(" sampler+%u[", w & 31);
            for (uint32_t k = 0; k < V3D71_SAMPLER_STATE_length; k += 4)
                PM_LOG("%x,", pm_word(q - (w & 31) + k));
            PM_LOG("]");
        }
    }
    return h;
}
static uint32_t pm_lowest_state(uint32_t from, uint32_t to, uint32_t list, uint32_t low) {
    uint32_t left, base;
    const uint8_t *p = pm_at(from, &left, &base);
    for (uint32_t i = 0; p && to >= from && to - from <= left && i + 4 <= to - from; i += 4) {
        const uint32_t w = pm_word(p + i);
        uint32_t l, b;
        if (w >= 0x100000 && pm_at(w, &l, &b) && b == list && (w & ~31u) < low) low = w & ~31u;
    }
    return low;
}

static uint64_t pm_vertices(uint64_t h, const struct V3D71_GL_SHADER_STATE_ATTRIBUTE_RECORD *a, uint32_t list,
                            uint32_t lo, uint32_t hi, uint32_t instances) {
    static const uint8_t bytes[8] = {
        [ATTRIBUTE_HALF_FLOAT] = 2, [ATTRIBUTE_FLOAT] = 4, [ATTRIBUTE_FIXED] = 4,        [ATTRIBUTE_BYTE] = 1,
        [ATTRIBUTE_SHORT] = 2,      [ATTRIBUTE_INT] = 4,   [ATTRIBUTE_INT2_10_10_10] = 4};
    const uint32_t n = (a->vec_size ? a->vec_size : 4) * bytes[a->type & 7];
    if (a->instance_divisor) lo = 0, hi = (instances - 1) / a->instance_divisor;
    if (!a->stride) lo = hi = 0;
    h = pm_mix(h, n | (uint64_t)a->stride << 16 | (uint64_t)a->type << 48);
    uint32_t left, base;
    const uint8_t *p = pm_at(a->address, &left, &base);
    if (p && base == list) return h; /* a draw without attributes */
    for (uint32_t v = lo; p && v <= hi && v - lo < 65536; v++) {
        const uint64_t at = (uint64_t)v * a->stride;
        if (at + n > left) break;
        /* A slot the caller never filled holds what was there: often an address, which reads as a float and a tiny
         * denormal. It differs from process to process and no shader that matters uses it. */
        for (uint32_t k = 0; k < n;) {
            if ((a->type & 7) == ATTRIBUTE_FLOAT && !(k & 7) && k + 8 <= n &&
                pm_word(p + at + k + 4) - 1 < 0xffff) {
                h = pm_mix(h, 0x7074), k += 8, pm_ptrs++;
                continue;
            }
            const uint32_t s = n - k < 4 ? n - k : 4;
            h = pm_hash(h, p + at + k, s), k += s;
        }
        if (v - lo < 8) {
            PM_LOG(" v%u*%u+%u:", v, a->stride, n);
            for (uint32_t k = 0; k + 4 <= n; k += 4)
                PM_LOG("%x,", pm_word(p + at + k));
        }
    }
    return h;
}

struct pm_draw {
    uint64_t hash;
    uint32_t x0, y0, x1, y1;
};

static uint64_t pm_shader(uint32_t va, uint32_t attrs, uint32_t lo, uint32_t hi, uint32_t instances) {
    uint32_t left, list;
    const uint8_t *p = pm_at(va, &left, &list);
    if (!p) {
        PM_BAD("shader record 0x%x", va);
        return 0;
    }
    struct V3D71_GL_SHADER_STATE_RECORD r;
    memset(&r, 0, sizeof(r));
    V3D71_GL_SHADER_STATE_RECORD_unpack(p, &r);
    const uint32_t code[3] = {r.fragment_shader_code_address, r.vertex_shader_code_address,
                              r.coordinate_shader_code_address};
    /* written in this order, the record behind them */
    const uint32_t uni[4] = {r.fragment_shader_uniforms_address, r.vertex_shader_uniforms_address,
                             r.coordinate_shader_uniforms_address, va};
    uint64_t h = pm_mix(1, attrs);
    for (int i = 0; i < 3; i++)
        h = pm_pointed(h, code[i]);
    uint32_t low = UINT32_MAX;
    for (int i = 0; i < 3; i++)
        low = pm_lowest_state(uni[i], uni[i + 1], list, low);
    for (int i = 0; i < 3; i++) {
        /* the gap before the record is what an earlier job left there */
        uint32_t end = uni[i + 1];
        PM_LOG(" u%d %016llx", i, (unsigned long long)h);
        h = pm_uniforms(h, uni[i], i == 2 ? uni[i] + (end - uni[i]) / 32 * 32 : end, list, low);
    }
    p += V3D71_GL_SHADER_STATE_RECORD_length;
    for (uint32_t i = 0; i < attrs; i++, p += V3D71_GL_SHADER_STATE_ATTRIBUTE_RECORD_length) {
        struct V3D71_GL_SHADER_STATE_ATTRIBUTE_RECORD a;
        V3D71_GL_SHADER_STATE_ATTRIBUTE_RECORD_unpack(p, &a);
        PM_LOG(" a%u %016llx", i, (unsigned long long)h);
        h = pm_vertices(h, &a, list, lo, hi, instances);
    }
    return h;
}

static bool pm_constant(uint32_t factor) {
    return factor >= V3D_BLEND_FACTOR_CONST_COLOR && factor <= V3D_BLEND_FACTOR_INV_CONST_ALPHA;
}

/* The blend colour outlives a job: V3D keeps the register, and a job that does not set it blends with
 * what the one before it left there. */
static uint64_t pm_blend_colour;

static uint32_t pm_draws(uint32_t start, uint32_t end, struct pm_draw **out) {
    static uint64_t zero[256];
    if (!zero[V3D71_FLUSH_opcode]) {
        static const uint8_t none[64];
        for (int i = 0; i < 256; i++)
            zero[i] = pm_hash(7, none, pm_length((uint8_t)i) ? pm_length((uint8_t)i) - 1 : 0);
    }
    uint64_t state[256];
    memcpy(state, zero, sizeof(state));
    if (pm_blend_colour) state[V3D71_BLEND_CONSTANT_COLOR_opcode] = pm_blend_colour;
    uint32_t left, base, n = 0, cap = 0, record = 0, attrs = 0, index = 0, x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    int32_t base_vertex = 0;
    bool blend = false, constant = false, coloured = false;
    struct pm_draw *d = NULL;
    const uint8_t *p = start != end ? pm_at(start, &left, &base) : NULL;
    for (uint32_t i = 0, len; p && i < end - start; i += len) {
        const uint8_t op = p[i], *q = p + i;
        if (!(len = pm_length(op))) {
            PM_BAD("bin list: opcode %u", op);
            break;
        }
        uint32_t count = 0, first = 0, size = 0, instances = 1;
        switch (op) {
        case V3D71_CLIP_WINDOW_opcode: {
            struct V3D71_CLIP_WINDOW c;
            V3D71_CLIP_WINDOW_unpack(q, &c);
            x0 = c.clip_window_left_pixel_coordinate;
            y0 = c.clip_window_bottom_pixel_coordinate;
            x1 = x0 + c.clip_window_width_in_pixels;
            y1 = y0 + c.clip_window_height_in_pixels;
            break;
        }
        case V3D71_BLEND_ENABLES_opcode:
            blend = q[1] != 0;
            constant = false; /* the factors follow */
            break;
        case V3D71_BLEND_CONSTANT_COLOR_opcode:
            coloured = true;
            break;
        case V3D71_BLEND_CFG_opcode: {
            struct V3D71_BLEND_CFG b;
            V3D71_BLEND_CFG_unpack(q, &b);
            constant |= pm_constant(b.color_blend_src_factor) || pm_constant(b.color_blend_dst_factor) ||
                        pm_constant(b.alpha_blend_src_factor) || pm_constant(b.alpha_blend_dst_factor);
            break;
        }
        case V3D71_GL_SHADER_STATE_opcode: {
            struct V3D71_GL_SHADER_STATE s;
            V3D71_GL_SHADER_STATE_unpack(q, &s);
            record = s.address;
            attrs = s.number_of_attribute_arrays;
            continue;
        }
        case V3D71_GL_SHADER_STATE_INCLUDING_GS_opcode:
            PM_BAD("layered draws are not modelled");
            continue;
        case V3D71_BASE_VERTEX_BASE_INSTANCE_opcode: {
            struct V3D71_BASE_VERTEX_BASE_INSTANCE s;
            V3D71_BASE_VERTEX_BASE_INSTANCE_unpack(q, &s);
            base_vertex = (int32_t)s.base_vertex;
            break;
        }
        case V3D71_INDEX_BUFFER_SETUP_opcode: {
            struct V3D71_INDEX_BUFFER_SETUP s;
            V3D71_INDEX_BUFFER_SETUP_unpack(q, &s);
            index = s.address;
            continue;
        }
        case V3D71_INDEXED_PRIM_LIST_opcode: {
            struct V3D71_INDEXED_PRIM_LIST s;
            V3D71_INDEXED_PRIM_LIST_unpack(q, &s);
            count = s.length, first = s.index_offset, size = 1u << s.index_type;
            break;
        }
        case V3D71_INDEXED_INSTANCED_PRIM_LIST_opcode: {
            struct V3D71_INDEXED_INSTANCED_PRIM_LIST s;
            V3D71_INDEXED_INSTANCED_PRIM_LIST_unpack(q, &s);
            count = s.instance_length, first = s.index_offset, size = 1u << s.index_type;
            instances = s.number_of_instances;
            break;
        }
        case V3D71_VERTEX_ARRAY_PRIMS_opcode: {
            struct V3D71_VERTEX_ARRAY_PRIMS s;
            V3D71_VERTEX_ARRAY_PRIMS_unpack(q, &s);
            count = s.length, first = s.index_of_first_vertex;
            break;
        }
        case V3D71_VERTEX_ARRAY_INSTANCED_PRIMS_opcode: {
            struct V3D71_VERTEX_ARRAY_INSTANCED_PRIMS s;
            V3D71_VERTEX_ARRAY_INSTANCED_PRIMS_unpack(q, &s);
            count = s.instance_length, first = s.index_of_first_vertex, instances = s.number_of_instances;
            break;
        }
        case V3D71_FLAT_SHADE_FLAGS_opcode:
        case V3D71_NON_PERSPECTIVE_FLAGS_opcode:
        case V3D71_CENTROID_FLAGS_opcode:
            state[op] = pm_hash(state[op], q + 1, len - 1); /* one packet per group of varyings */
            continue;
        case V3D71_TILE_BINNING_MODE_CFG_opcode:
        case V3D71_START_TILE_BINNING_opcode:
        case V3D71_FLUSH_VCD_CACHE_opcode:
        case V3D71_OCCLUSION_QUERY_COUNTER_opcode:
        case V3D71_NUMBER_OF_LAYERS_opcode:
        case V3D71_FLUSH_opcode:
            continue;
        }
        if (!count) {
            state[op] = pm_hash(7, q + 1, len - 1);
            continue;
        }
        if (blend && constant && !coloured) PM_BAD("a draw blends with the colour an earlier job left");
        uint64_t h = pm_hash(op, q + 1, len - 1);
        for (int s = 0; s < 256; s++) {
            /* set only by draws that blend, and only used by them */
            if (!blend && s == V3D71_BLEND_CFG_opcode) continue;
            if (!(blend && constant) && s == V3D71_BLEND_CONSTANT_COLOR_opcode) continue;
            if (state[s] != zero[s]) h = pm_mix(h, state[s] + (uint64_t)s);
        }
        state[V3D71_FLAT_SHADE_FLAGS_opcode] = zero[V3D71_FLAT_SHADE_FLAGS_opcode];
        state[V3D71_NON_PERSPECTIVE_FLAGS_opcode] = zero[V3D71_NON_PERSPECTIVE_FLAGS_opcode];
        state[V3D71_CENTROID_FLAGS_opcode] = zero[V3D71_CENTROID_FLAGS_opcode];
        uint32_t lo = first, hi = first + count - 1;
        if (size) {
            uint32_t l, b;
            const uint8_t *ix = pm_at(index + first, &l, &b);
            lo = UINT32_MAX, hi = 0;
            if (!ix || (uint64_t)count * size > l) {
                PM_BAD("%u indices at 0x%x", count, index);
                count = 0;
            }
            h = pm_hash(h, ix, (size_t)count * size);
            for (uint32_t k = 0; k < count; k++) {
                uint32_t v = 0;
                memcpy(&v, ix + (size_t)k * size, size);
                if (v == (size == 4 ? 0xffffffffu : (1u << (8 * size)) - 1)) continue;
                if (v < lo) lo = v;
                if (v > hi) hi = v;
            }
            if (lo > hi) lo = hi = 0;
        }
        PM_LOG("  D %u,%u,%u,%u op %u state %016llx", x0, y0, x1, y1, op, (unsigned long long)h);
        h = pm_mix(h, pm_shader(record, attrs, lo + (uint32_t)base_vertex, hi + (uint32_t)base_vertex,
                                instances ? instances : 1));
        if (n == cap) d = realloc(d, (cap = cap ? 2 * cap : 64) * sizeof(*d));
        PM_LOG(" = %016llx\n", (unsigned long long)h);
        d[n++] = (struct pm_draw){h, x0, y0, x1, y1};
        pm.draws++;
    }
    pm_blend_colour = state[V3D71_BLEND_CONSTANT_COLOR_opcode];
    *out = d;
    return n;
}

/* ---- render lists ---- */
static uint32_t pm_cpp(uint32_t image) {
    switch (image) {
    case V3D_OUTPUT_IMAGE_FORMAT_R8:
    case V3D_OUTPUT_IMAGE_FORMAT_R8UI:
    case V3D_OUTPUT_IMAGE_FORMAT_R8I:
    case V3D_OUTPUT_IMAGE_FORMAT_S8:
        return 1;
    case V3D_OUTPUT_IMAGE_FORMAT_RG8:
    case V3D_OUTPUT_IMAGE_FORMAT_RG8UI:
    case V3D_OUTPUT_IMAGE_FORMAT_RG8I:
    case V3D_OUTPUT_IMAGE_FORMAT_R16F:
    case V3D_OUTPUT_IMAGE_FORMAT_R16UI:
    case V3D_OUTPUT_IMAGE_FORMAT_R16I:
        return 2;
    case V3D_OUTPUT_IMAGE_FORMAT_RGBA16F:
    case V3D_OUTPUT_IMAGE_FORMAT_RGBA16UI:
    case V3D_OUTPUT_IMAGE_FORMAT_RGBA16I:
    case V3D_OUTPUT_IMAGE_FORMAT_RG32F:
    case V3D_OUTPUT_IMAGE_FORMAT_RG32UI:
    case V3D_OUTPUT_IMAGE_FORMAT_RG32I:
        return 8;
    case V3D_OUTPUT_IMAGE_FORMAT_RGBA32F:
    case V3D_OUTPUT_IMAGE_FORMAT_RGBA32UI:
    case V3D_OUTPUT_IMAGE_FORMAT_RGBA32I:
        return 16;
    default:
        return 4;
    }
}

/* the pictures jobs stored, for the caller to compare */
static struct pm_target {
    uint32_t va, w, h, stride, cpp;
    bool fresh; /* stored since the caller cleared this */
} pm_targets[4096];
static uint32_t pm_ntargets;
static void pm_note_target(uint32_t va, uint32_t w, uint32_t h, uint32_t stride, uint32_t cpp) {
    for (uint32_t i = 0; i < pm_ntargets; i++)
        if (pm_targets[i].va == va) {
            pm_targets[i] = (struct pm_target){va, w, h, stride, cpp, true};
            return;
        }
    if (pm_ntargets < 4096) pm_targets[pm_ntargets++] = (struct pm_target){va, w, h, stride, cpp, true};
}

struct pm_access {
    uint32_t rt, va, stride, cpp;
    bool raster;
};
static void pm_cl(uint32_t bcl_start, uint32_t bcl_end, uint32_t rcl_start, uint32_t rcl_end) {
    struct pm_draw *draw = NULL;
    const uint32_t ndraw = pm_draws(bcl_start, bcl_end, &draw);
    uint32_t left, base, w = 0, h = 0, tw = 0, th = 0, sw = 0, sh = 0, nl = 0, ns = 0;
    const uint8_t *p = pm_at(rcl_start, &left, &base);
    uint64_t clear[4] = {0}, *px[4] = {0};
    uint64_t seen = 0, all = 0;
    struct pm_access load[8], store[8];
#ifdef PM_TRACE
    bool all_said = false;
#endif
    static const struct V3D71_TILE_RENDERING_MODE_CFG_RENDER_TARGET_PART1 part1 = {
        V3D71_TILE_RENDERING_MODE_CFG_RENDER_TARGET_PART1_header};
    static const struct V3D71_TILE_RENDERING_MODE_CFG_RENDER_TARGET_PART2 part2 = {
        V3D71_TILE_RENDERING_MODE_CFG_RENDER_TARGET_PART2_header};
    pm.jobs++;
    for (uint32_t i = 0, len; p && i < rcl_end - rcl_start; i += len) {
        const uint8_t op = p[i], *q = p + i;
        if (!(len = pm_length(op))) {
            PM_BAD("render list: opcode %u", op);
            break;
        }
        if (op == V3D71_TILE_RENDERING_MODE_CFG_COMMON_opcode) { /* its sub-id: which of them */
            const uint32_t sub = q[1] & 7;
            if (sub == 0) {
                struct V3D71_TILE_RENDERING_MODE_CFG_COMMON c;
                V3D71_TILE_RENDERING_MODE_CFG_COMMON_unpack(q, &c);
                w = c.image_width_pixels, h = c.image_height_pixels;
                tw = 8u << c.log2_tile_width, th = 8u << c.log2_tile_height;
                for (uint32_t y = 0; y < h; y += PM_STEP)
                    for (uint32_t x = pm_first_x(y); x < w; x += PM_STEP)
                        all++;
            } else if ((q[1] & 7) == part1.sub_id) {
                struct V3D71_TILE_RENDERING_MODE_CFG_RENDER_TARGET_PART1 c;
                V3D71_TILE_RENDERING_MODE_CFG_RENDER_TARGET_PART1_unpack(q, &c);
                clear[c.render_target_number & 3] = c.clear_color_low_bits;
            } else if ((q[1] & 7) == part2.sub_id) {
                struct V3D71_TILE_RENDERING_MODE_CFG_RENDER_TARGET_PART2 c;
                V3D71_TILE_RENDERING_MODE_CFG_RENDER_TARGET_PART2_unpack(q, &c);
                /* not c.clear_color_mid_bits: the unpack helper masks fields of more than 32 bits wrongly */
                clear[c.render_target_number & 3] |= (uint64_t)pm_word(q + 4) << 32;
            }
        } else if (op == V3D71_MULTICORE_RENDERING_SUPERTILE_CFG_opcode) {
            struct V3D71_MULTICORE_RENDERING_SUPERTILE_CFG c;
            V3D71_MULTICORE_RENDERING_SUPERTILE_CFG_unpack(q, &c);
            sw = c.supertile_width_in_tiles * tw, sh = c.supertile_height_in_tiles * th;
        } else if (op == V3D71_START_ADDRESS_OF_GENERIC_TILE_LIST_opcode) {
            const uint8_t *g = pm_at(pm_word(q + 1), &left, &base);
            nl = ns = 0;
            for (uint32_t k = 0, l; g && g[k] != V3D71_RETURN_FROM_SUB_LIST_opcode; k += l) {
                if (!(l = pm_length(g[k]))) {
                    PM_BAD("tile list: opcode %u", g[k]);
                    break;
                }
                if (g[k] == V3D71_LOAD_TILE_BUFFER_GENERAL_opcode && nl < 8) {
                    struct V3D71_LOAD_TILE_BUFFER_GENERAL t;
                    V3D71_LOAD_TILE_BUFFER_GENERAL_unpack(g + k, &t);
                    load[nl++] = (struct pm_access){t.buffer_to_load, t.address, t.height_in_ub_or_stride,
                                                    pm_cpp(t.input_image_format),
                                                    t.memory_format == V3D_MEMORY_FORMAT_RASTER};
                } else if (g[k] == V3D71_STORE_TILE_BUFFER_GENERAL_opcode && ns < 8) {
                    struct V3D71_STORE_TILE_BUFFER_GENERAL t;
                    V3D71_STORE_TILE_BUFFER_GENERAL_unpack(g + k, &t);
                    if (t.buffer_to_store == NONE) continue;
                    store[ns++] = (struct pm_access){t.buffer_to_store, t.address, t.height_in_ub_or_stride,
                                                     pm_cpp(t.output_image_format),
                                                     t.memory_format == V3D_MEMORY_FORMAT_RASTER};
                }
            }
        } else if (op == V3D71_SUPERTILE_COORDINATES_opcode) {
#ifdef PM_TRACE
            for (uint32_t k = 0; PM_TRACE && !all_said && k < nl; k++)
                if (load[k].raster && load[k].rt == RENDER_TARGET_0)
                    PM_LOG("L %ux%u %016llx\n", w, h,
                           (unsigned long long)pm_raster_hash(load[k].va, load[k].stride, w, h, load[k].cpp));
            all_said = true;
#endif
            const uint32_t sx = q[1] * sw, sy = q[2] * sh;
            const uint32_t ex = sx + sw < w ? sx + sw : w, ey = sy + sh < h ? sy + sh : h;
            if (sx >= ex || sy >= ey) continue;
            const uint64_t area = (uint64_t)(ex - sx) * (ey - sy);
            for (uint32_t r = 0; r < 4; r++) {
                uint32_t cpp = 0;
                const struct pm_access *from = NULL;
                for (uint32_t k = 0; k < ns; k++)
                    if (store[k].rt == RENDER_TARGET_0 + r) cpp = store[k].cpp;
                for (uint32_t k = 0; k < nl; k++)
                    if (load[k].rt == RENDER_TARGET_0 + r) from = &load[k], cpp = load[k].cpp;
                if (!cpp) continue;
                if (from) pm.load_bytes += area * cpp;
                const uint8_t *m = NULL;
                if (from && (!from->raster || !(m = pm_at(from->va, &left, &base)) ||
                             (uint64_t)(ey - 1) * from->stride + (uint64_t)ex * cpp > left)) {
                    PM_BAD("load from 0x%x", from->va);
                    m = NULL;
                }
                if (!px[r]) px[r] = calloc((size_t)(h / PM_STEP + 1) * (w / PM_STEP + 1), sizeof(uint64_t));
                for (uint32_t y = (sy + PM_STEP - 1) / PM_STEP * PM_STEP; y < ey; y += PM_STEP) {
                    const uint32_t fx = pm_first_x(y);
                    uint32_t x = sx <= fx ? fx : fx + (sx - fx + PM_STEP - 1) / PM_STEP * PM_STEP;
                    for (; x < ex; x += PM_STEP) {
                        uint64_t v = m ? pm_read(m + (size_t)y * from->stride + x * cpp, cpp) : clear[r];
                        v = pm_keep(v, cpp);
                        for (uint32_t k = 0; k < ndraw; k++)
                            if (x >= draw[k].x0 && x < draw[k].x1 && y >= draw[k].y0 && y < draw[k].y1)
                                v = pm_keep(
                                    pm_mix(pm_mix(v, draw[k].hash), (uint64_t)y << 32 | x | r << 28) >>
                                        (cpp < 8 ? 7 : 0),
                                    cpp);
                        px[r][(size_t)(y / PM_STEP) * (w / PM_STEP + 1) + x / PM_STEP] = v;
                        if (r == 0) seen++;
                        for (uint32_t s = 0; s < ns; s++) {
                            if (store[s].rt != RENDER_TARGET_0 + r || !store[s].raster) continue;
                            uint8_t *o = pm_at(store[s].va, &left, &base);
                            const uint64_t at = (uint64_t)y * store[s].stride + (uint64_t)x * cpp;
                            if (!o || at + cpp > left) {
                                PM_BAD("store to 0x%x", store[s].va);
                                continue;
                            }
                            memcpy(o + at, &v, cpp < 8 ? cpp : 8);
                        }
                    }
                }
                for (uint32_t s = 0; s < ns; s++)
                    if (store[s].rt == RENDER_TARGET_0 + r)
                        *(store[s].raster ? &pm.store_bytes : &pm.tiled_bytes) += area * cpp;
            }
        }
    }
    for (uint32_t s = 0; s < ns; s++) {
        const uint32_t r = store[s].rt - RENDER_TARGET_0;
        if (r > 3 || !px[r]) continue;
        if (store[s].raster) {
            pm_note_target(store[s].va, w, h, store[s].stride, store[s].cpp);
            continue;
        }
        if (seen != all) PM_BAD("a tiled copy of part of the picture");
        uint64_t hash = pm_mix(w, h);
        for (uint32_t y = 0; y < h; y += PM_STEP)
            for (uint32_t x = pm_first_x(y); x < w; x += PM_STEP)
                hash = pm_mix(hash, px[r][(size_t)(y / PM_STEP) * (w / PM_STEP + 1) + x / PM_STEP]);
        pm_set_image(store[s].va, w, h, store[s].cpp, seen == all ? hash : 0xbad);
    }
    for (uint32_t s = 0; s < ns; s++) /* what it left behind, for a trace */
        if (store[s].raster && store[s].rt == RENDER_TARGET_0)
            PM_LOG("S %ux%u %016llx\n", w, h,
                   (unsigned long long)pm_raster_hash(store[s].va, store[s].stride, w, h, store[s].cpp));
    for (int r = 0; r < 4; r++)
        free(px[r]);
    PM_LOG("J %ux%u loads %u stores %u draws %u to 0x%x\n", w, h, nl, ns, ndraw, ns ? store[0].va : 0);
    free(draw);
}
