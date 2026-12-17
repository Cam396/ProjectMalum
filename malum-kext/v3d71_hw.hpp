#pragma once
/* Clean-room Broadcom VideoCore VII (V3D 7.1.7) Hardware Abstraction Layer.
 *
 * Implements power-on/reset (PM_GRAFX_2712 + V3D_SMS), 4 GiB flat 1-level MMU,
 * Buffer Object (BO) lifecycle, TFU 2D blit engine, CLE 3D binning/rendering
 * with dynamic OOM overflow pool, and CSD 12/16-QPU SIMD16 compute engine.
 */

#include <stddef.h>
#include <stdint.h>

#include "vma2_kpi.hpp"

namespace ravyn::v3d {

struct TfuJobReq {
    uint32_t icfg;
    uint32_t iia;
    uint32_t iis;
    uint32_t ica;
    uint32_t iua;
    uint32_t ioa;
    uint32_t ios;
    uint32_t ioc;
    uint32_t coef[4];
};

struct ClJobReq {
    uint32_t bcl_start;
    uint32_t bcl_end;
    uint32_t rcl_start;
    uint32_t rcl_end;
    uint32_t qma;
    uint32_t qms;
    uint32_t qts;
};

struct ClBatchReq {
    ClJobReq cl;
    uint32_t pre_sync_count;
    uint32_t post_sync_count;
    uint32_t pre_sync_handles[32];
    uint32_t post_sync_handles[4];
};
static_assert(sizeof(ClJobReq) == 28u, "ClJobReq ABI size");
static_assert(sizeof(ClBatchReq) == 180u, "ClBatchReq ABI size");
static_assert(offsetof(ClBatchReq, pre_sync_count) == 28u, "ClBatchReq::pre_sync_count offset");
static_assert(offsetof(ClBatchReq, post_sync_count) == 32u, "ClBatchReq::post_sync_count offset");
static_assert(offsetof(ClBatchReq, pre_sync_handles) == 36u, "ClBatchReq::pre_sync_handles offset");
static_assert(offsetof(ClBatchReq, post_sync_handles) == 164u, "ClBatchReq::post_sync_handles offset");

struct CsdJobReq {
    uint32_t cfg[7];
    uint32_t cfg7;
};

/* Binary ABI shared with RavynV3DMetal / userspace IOAccelV3DUserClient (selector 0) */
struct DeviceInfo {
    uint32_t hub_ident0;
    uint32_t hub_ident1;
    uint32_t hub_ident2;
    uint32_t hub_ident3;
    uint32_t core_ident0;
    uint32_t core_ident1;
    uint32_t core_ident2;
    uint32_t ver;
    uint32_t iprev;
    uint32_t total_qpus;
    uint32_t va_width;
    uint32_t pa_width;
    uint32_t board_rev;
    uint32_t arm_cur_hz;
    uint32_t arm_meas_hz;
    uint32_t arm_max_hz;
    uint32_t v3d_cur_hz;
    uint32_t v3d_meas_hz;
    uint32_t v3d_max_hz;
    uint32_t temp_millic;
    uint32_t throttled;
    uint32_t self_test_pass;
    uint32_t self_test_mbps;
    uint32_t csd_self_test_pass;
    uint32_t csd_gflops_x10;
    uint32_t fb_blit_avg_us;
    uint64_t fb_blits;
    uint64_t tfu_jobs;
    uint64_t cl_jobs;
    uint64_t csd_jobs;
};

inline constexpr uint32_t kBoFlagWriteCombine = (1u << 0);
inline constexpr uint32_t kBoFlagsValidMask = kBoFlagWriteCombine;

struct BoCreateResult {
    uint32_t handle;
    uint32_t gpu_va;
    uint64_t aligned_size;
    uint32_t flags;
};

bool init() noexcept;
bool is_online() noexcept;

void query_info(DeviceInfo &out) noexcept;
/* BO ownership: every user-client BO records an opaque owner id (the user client's address).
 * Free, map and cache-sync only succeed for the owner; release_owner frees everything a client
 * left behind when it closes. Driver-internal BOs (OOM overflow, scanout FB) use kKernelOwner
 * and can never be freed from user space. Note: all clients still share one GPU address space,
 * so a submitted control list can reach any mapped GPU VA; this is not a security boundary. */
inline constexpr uintptr_t kKernelOwner = 0u;
bool create_bo(size_t req_size, uintptr_t owner, BoCreateResult &out, uint32_t flags = 0u) noexcept;
bool import_iosurface(uint32_t surface_id, task_t task, uintptr_t owner, BoCreateResult &out) noexcept;
bool get_or_map_fb_gpu_va(uint64_t phys_addr, size_t size_bytes, BoCreateResult &out) noexcept;
bool destroy_bo(uint32_t handle, uintptr_t owner) noexcept;
uint32_t release_owner(uintptr_t owner) noexcept;
IOMemoryDescriptor *retain_bo_memory(uint32_t handle, uintptr_t owner) noexcept;
bool is_bo_write_combined(uint32_t handle, uintptr_t owner) noexcept;
bool cache_sync_bo(uint32_t handle, uintptr_t owner) noexcept;

bool submit_tfu(const TfuJobReq &req, uintptr_t owner, uint64_t *elapsed_us) noexcept;
bool submit_cl(const ClJobReq &req, uintptr_t owner, uint64_t *elapsed_us) noexcept;
bool submit_cl_batch(const ClBatchReq &req, uintptr_t owner, uint64_t *elapsed_us) noexcept;
bool submit_csd(const CsdJobReq &req, uintptr_t owner, uint64_t *elapsed_us) noexcept;

}  // namespace ravyn::v3d
