// SPDX-License-Identifier: MIT
// From Pectin by Cosmo (github.com/Cosmo/pectin), used with permission.
#pragma once
#include <stdint.h>

// V3D user client requests shared by the kernel, Metal and AIR renderers.
// These are the wire records. Keep renderer-specific job state outside them.
enum PectinV3DMethod {
    PECTIN_GPU_INFO = 0,
    PECTIN_SET_CLOCKS = 1,
    PECTIN_CREATE_BUFFER = 2,
    PECTIN_RELEASE_BUFFER = 3,
    PECTIN_SUBMIT_TFU = 4,
    PECTIN_SUBMIT_CL = 5,
    PECTIN_SUBMIT_CSD = 6,
    PECTIN_SYNC_BUFFER = 7,
    PECTIN_IMPORT_SURFACE = 8,
    PECTIN_FRAMEBUFFER_INFO = 9,
    PECTIN_FRAMEBUFFER_VA = 10,
    PECTIN_SUBMIT_BATCH = 11,
    PECTIN_SUBMIT_CL2 = 12,
    PECTIN_SUBMIT_TFU2 = 13,
    PECTIN_WAIT_SEQNO = 14,
    PECTIN_QUERY_QUEUE = 15,
    PECTIN_ACQUIRE_SCANOUT = 16,
    PECTIN_FLIP_SCANOUT = 17,
    PECTIN_ENABLE_DISPLAY_SWAPS = 19,
    PECTIN_REGISTER_SCANOUT_CONVERSION = 20,
    PECTIN_DIRECT_SCANOUT = 21,
    PECTIN_SUBMIT_CSD2 = 22,
};

enum PectinDisplayMemory {
    PECTIN_FB_PRIMARY = 0xFB00,
    PECTIN_FB_BACK = 0xFB01,
};

// Optional third WAIT_SEQNO input. Only the submitting client can cancel
// its own pending job. Active jobs must finish before scratch is reusable.
enum { PECTIN_WAIT_RELEASE = 1 };

enum { PECTIN_JOB_BUFFERS = 64, PECTIN_JOB_CACHE_SYNC = 1 };

// Handles uniquely identify driver allocations. Imported surfaces must first
// be excluded by the kernel, since two handles can refer to the same storage.
static inline int pectin_disjoint_jobs(const uint32_t *a, uint32_t na, const uint32_t *b, uint32_t nb) {
    if (!na || !nb || na > PECTIN_JOB_BUFFERS || nb > PECTIN_JOB_BUFFERS) return 0;
    for (uint32_t i = 0; i < na; ++i)
        for (uint32_t j = 0; j < nb; ++j)
            if (a[i] == b[j]) return 0;
    return 1;
}

// GET_INFO returns 26 words followed by four 64-bit counters.
typedef struct {
    uint32_t hub_ident0, hub_ident1, hub_ident2, hub_ident3;
    uint32_t core_ident0, core_ident1, core_ident2;
    uint32_t ver, iprev, total_qpus, va_width, pa_width, board_rev;
    uint32_t arm_cur_hz, arm_meas_hz, arm_max_hz;
    uint32_t v3d_cur_hz, v3d_meas_hz, v3d_max_hz;
    uint32_t temp_millic, throttled;
    uint32_t self_test_pass, self_test_mbps, csd_self_test_pass, csd_gflops_x10;
    uint32_t fb_blit_avg_us;
    uint64_t fb_blits, tfu_jobs, cl_jobs, csd_jobs;
} PectinGpuInfo;

typedef struct {
    uint32_t icfg, iia, iis, ica, iua, ioa, ios, ioc;
    uint32_t coef[4];
} PectinTfuJob;

typedef struct {
    uint32_t bcl_start, bcl_end, rcl_start, rcl_end;
    uint32_t qma, qms, qts;
} PectinClJob;

typedef struct {
    uint32_t cfg[7], cfg7;
} PectinCsdJob;

typedef struct {
    PectinClJob cl;
    uint32_t pre_sync_count, post_sync_count;
    uint32_t pre_sync_handles[32], post_sync_handles[4];
} PectinClBatch;

typedef struct {
    PectinClJob cl;
    uint32_t flags, bo_count, bo_handles[PECTIN_JOB_BUFFERS];
} PectinQueuedCl;

typedef struct {
    PectinTfuJob tfu;
    uint32_t flags, bo_count, bo_handles[PECTIN_JOB_BUFFERS];
} PectinQueuedTfu;

typedef struct {
    PectinCsdJob csd;
    uint32_t bo_count, bo_handles[PECTIN_JOB_BUFFERS];
} PectinQueuedCsd;

// The optional sixth queue statistic counts completed render/compute pairs.
enum { PECTIN_QUEUE_PAIRED = 5, PECTIN_QUEUE_WORDS = 6 };

#ifdef __cplusplus
#define PECTIN_JOB_CHECK static_assert
#else
#define PECTIN_JOB_CHECK _Static_assert
#endif
#define PECTIN_JOB_LAYOUT(type, bytes, member, offset)                                                       \
    PECTIN_JOB_CHECK(sizeof(type) == bytes && __builtin_offsetof(type, member) == offset, #type " ABI")

PECTIN_JOB_LAYOUT(PectinGpuInfo, 136, ver, 28);
PECTIN_JOB_LAYOUT(PectinGpuInfo, 136, total_qpus, 36);
PECTIN_JOB_LAYOUT(PectinGpuInfo, 136, fb_blits, 104);
PECTIN_JOB_LAYOUT(PectinTfuJob, 48, ioc, 28);
PECTIN_JOB_LAYOUT(PectinClJob, 28, qma, 16);
PECTIN_JOB_LAYOUT(PectinCsdJob, 32, cfg7, 28);
PECTIN_JOB_LAYOUT(PectinClBatch, 180, pre_sync_handles, 36);
PECTIN_JOB_LAYOUT(PectinClBatch, 180, post_sync_handles, 164);
PECTIN_JOB_LAYOUT(PectinQueuedCl, 292, bo_handles, 36);
PECTIN_JOB_LAYOUT(PectinQueuedTfu, 312, bo_handles, 56);
PECTIN_JOB_LAYOUT(PectinQueuedCsd, 292, bo_handles, 36);
#undef PECTIN_JOB_LAYOUT
#undef PECTIN_JOB_CHECK
