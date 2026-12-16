#pragma once
/* Clean-room Broadcom VideoCore VII (V3D 7.1.7) Hardware Abstraction Layer.
 *
 * Implements power-on/reset (PM_GRAFX_2712 + V3D_SMS), 4 GiB flat 1-level MMU,
 * Buffer Object (BO) lifecycle, TFU 2D blit engine, CLE 3D binning/rendering
 * with dynamic OOM overflow pool, and CSD 12/16-QPU SIMD16 compute engine.
 *
 * uAPI v2 queue types and completion history adapted from Pectin by Cosmo
 * (github.com/Cosmo/pectin), used with permission.
 */

#include <stddef.h>
#include <stdint.h>

#include "gpu/completion.hpp"
#include "gpu/v3d_jobs.h"
#include "vma2_kpi.hpp"

namespace ravyn::v3d {

using TfuJobReq = PectinTfuJob;
using ClJobReq = PectinClJob;
using ClBatchReq = PectinClBatch;
using CsdJobReq = PectinCsdJob;
using DeviceInfo = PectinGpuInfo;

struct BoCreateResult {
    uint32_t handle;
    uint32_t gpu_va;
    uint64_t aligned_size;
};

struct PerfStats {
    uint64_t cl_us;
    uint64_t csd_us;
    uint64_t tfu_us;
    uint64_t alloc_bytes;
    uint64_t recoveries;
    uint64_t failed_resets;
};

bool init() noexcept;
bool is_online() noexcept;

void query_info(DeviceInfo &out) noexcept;
void query_perf_stats(PerfStats &out) noexcept;
/* BO ownership: every user-client BO records an opaque owner id (the user client's address).
 * Free, map and cache-sync only succeed for the owner; release_owner frees everything a client
 * left behind when it closes. Driver-internal BOs (OOM overflow, scanout FB) use kKernelOwner
 * and can never be freed from user space. Note: all clients still share one GPU address space,
 * so a submitted control list can reach any mapped GPU VA; this is not a security boundary. */
inline constexpr uintptr_t kKernelOwner = 0u;
bool create_bo(size_t req_size, uintptr_t owner, BoCreateResult &out) noexcept;
bool import_iosurface(uint32_t surface_id, task_t task, uintptr_t owner, BoCreateResult &out) noexcept;
bool get_or_map_fb_gpu_va(uint64_t phys_addr, size_t size_bytes, BoCreateResult &out) noexcept;
bool destroy_bo(uint32_t handle, uintptr_t owner) noexcept;
uint32_t release_owner(uintptr_t owner) noexcept;
IOMemoryDescriptor *retain_bo_memory(uint32_t handle, uintptr_t owner) noexcept;
bool cache_sync_bo(uint32_t handle, uintptr_t owner) noexcept;

bool submit_tfu(const TfuJobReq &req, uintptr_t owner, uint64_t *elapsed_us) noexcept;
bool submit_cl(const ClJobReq &req, uintptr_t owner, uint64_t *elapsed_us) noexcept;
bool submit_cl_batch(const ClBatchReq &req, uintptr_t owner, uint64_t *elapsed_us) noexcept;
bool submit_csd(const CsdJobReq &req, uintptr_t owner, uint64_t *elapsed_us) noexcept;

inline constexpr uint32_t kV2MaxJobBos = PECTIN_JOB_BUFFERS;
inline constexpr uint32_t kV2FlagCacheSync = PECTIN_JOB_CACHE_SYNC;
using ClJobReqV2 = PectinQueuedCl;
using TfuJobReqV2 = PectinQueuedTfu;
using CsdJobReqV2 = PectinQueuedCsd;

struct QueueStatus {
    uint64_t submitted;
    uint64_t completed;
    uint64_t last_failed;
    uint64_t failed_jobs;
    uint32_t queued;
    uint64_t paired;
    JobOutcome outcome;
};

enum class V2Result : uint32_t { kOk = 0, kBadArgs, kRejected, kQueueFull, kOffline };

V2Result submit_cl_v2(const ClJobReqV2 &req, uintptr_t owner, uint64_t *seqno) noexcept;
V2Result submit_csd_v2(const CsdJobReqV2 &req, uintptr_t owner, uint64_t *seqno) noexcept;
V2Result submit_tfu_v2(const TfuJobReqV2 &req, uintptr_t owner, uint64_t *seqno) noexcept;
bool wait_seqno(uint64_t seqno, uint64_t timeout_us, QueueStatus &st, uintptr_t release_owner = 0) noexcept;
void query_queue(QueueStatus &st) noexcept;
void quiesce_owner(uintptr_t owner) noexcept;

} // namespace ravyn::v3d
