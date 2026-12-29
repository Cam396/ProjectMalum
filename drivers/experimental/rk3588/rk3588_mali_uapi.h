// SPDX-License-Identifier: MIT
#pragma once
/* Mali-G610 IOKit ABI v3. Selectors 0x105 through 0x108 are retired. */
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

enum {
    /* Bump whenever an existing selector's contract changes incompatibly.
     * v1: PR #57 auto-mapped GPU VA in MALUM_CREATE_BUFFER / MALUM_IMPORT_SURFACE (open type=0).
     * v2: Panthor VM_BIND model — MALUM_CREATE_BUFFER / MALUM_IMPORT_SURFACE allocate
     *     MALUM_MALI_BO_UNMAPPED BOs and return the BO handle in out[1]; clients must pass
     *     MALUM_MALI_CLIENT_TYPE to IOServiceOpen() on RavynRk3588Accelerator.
     * v3: whoever maps the planes shows a picture when MALUM_MALI_WAIT_SWAP names its surface, not when it is drawn. */
    MALUM_MALI_ABI_VERSION = 3u,
    MALUM_MALI_MAX_BO_BYTES = 256u * 1024u * 1024u,
    MALUM_MALI_MAX_CALL_BYTES = 4u * 1024u * 1024u,
    MALUM_MALI_MAX_TIMEOUT_US = 5000000u,
    MALUM_MALI_BO_HANDLE_BASE = 0x1000u,
    MALUM_MALI_HEAP_MIN_CHUNK = 128u * 1024u,
    MALUM_MALI_HEAP_MAX_CHUNK = 8u * 1024u * 1024u,
    MALUM_MALI_HEAP_MAX_CHUNKS = 128u,
    MALUM_MALI_MAX_WAIT_SURFACES = 32u,
    MALUM_MALI_CLIENT_TYPE_BASE = 0x4D414C00u, /* 'MAL\0' | ABI version in low 8 bits */
    MALUM_MALI_CLIENT_TYPE = MALUM_MALI_CLIENT_TYPE_BASE | MALUM_MALI_ABI_VERSION,
};

static inline int malum_mali_client_type_matches(uint32_t type) {
    return type == MALUM_MALI_CLIENT_TYPE;
}

/* Mali-G610 IOKit externalMethod selectors on RavynRk3588Accelerator. */
enum MalumMaliMethod {
    MALUM_MALI_GET_INFO = 0x100u,
    /* scalarIn = { size_bytes, flags } -> scalarOut = { handle, gpu_va, aligned_size } */
    MALUM_MALI_BO_ALLOC = 0x101u,
    /* scalarIn = { iosurface_id, flags } -> scalarOut = { handle, gpu_va, aligned_size } */
    MALUM_MALI_BO_IMPORT_IOSURFACE = 0x102u,
    /* scalarIn = { handle } */
    MALUM_MALI_BO_FREE = 0x103u,
    /* scalarIn = { handle, offset, length, sync_op } */
    MALUM_MALI_BO_SYNC = 0x104u,
    /* scalarIn = { chunk_size, initial_chunks, max_chunks, target_in_flight }
     * -> scalarOut = { heap_handle, heap_ctx_gpu_va, first_chunk_gpu_va } */
    MALUM_MALI_HEAP_CREATE = 0x109u,
    /* scalarIn = { heap_handle } */
    MALUM_MALI_HEAP_DESTROY = 0x10Au,
    /* structOut = MalumMaliPanthorInfo */
    MALUM_MALI_GET_PANTHOR_INFO = 0x10Bu,
    /* structIn = MalumMaliVmBind */
    MALUM_MALI_VM_BIND = 0x10Cu,
    /* Privileged scanout only: scalarIn = { flags } for visible, or { flags, acquired plane } -> MalumMaliFbBoOut */
    MALUM_MALI_BO_IMPORT_FB = 0x10Du,
    /* structIn = MalumMaliStreamSubmit -> scalarOut = { seqno, elapsed_us } */
    MALUM_MALI_SUBMIT_STREAM = 0x10Eu,
    /* structIn = MalumMaliSurfaceWriting */
    MALUM_MALI_SURFACE_WRITING = 0x10Fu,
    /* structIn = MalumMaliSurfaceWait */
    MALUM_MALI_SURFACE_WAIT = 0x110u,
    /* Privileged, double-buffer only. Acquire -> {plane, ticket}. Finish {ticket, action}.
     * Busy never permits drawing. Unsupported keeps the single-framebuffer path. */
    MALUM_MALI_ACQUIRE_SCANOUT = 0x111u,
    MALUM_MALI_FINISH_SCANOUT = 0x112u,
    /* Optional desktop FIFO. Open returns a unique session. Enqueue(session, StreamSubmit)
     * returns a fence. Wait(session, fence) returns completed and first lost (0 if none).
     * OPEN with one input FIFO_FLIP requests queued flips with explicit results.
     * Old kernels reject that input, so use the userspace queue on rejection.
     * WAIT with a third output returns the requested fence for an accepted flip,
     * zero otherwise. Results expire after 128 further retirements.
     * Close(session) requires an idle ring. A lost session cannot accept new streams. */
    MALUM_MALI_FIFO_OPEN = 0x113u,
    MALUM_MALI_FIFO_SUBMIT = 0x114u,
    MALUM_MALI_FIFO_WAIT = 0x115u,
    MALUM_MALI_FIFO_CLOSE = 0x116u,
    /* Privileged GPU_DONE with the source IOSurface ID. scalarIn = {ticket, surface_id}. */
    MALUM_MALI_FINISH_PICTURE = 0x117u,
    /* scalarIn = {session, ticket, surface_id or 0} -> fence. GPU_DONE for the acquired ticket, in the ring's order:
     * behind the streams enqueued before it, and whatever is enqueued later belongs to the next picture. A flip that
     * is refused does not lose the stream. Cancel any remaining ticket on failure. */
    MALUM_MALI_FIFO_FLIP = 0x118u,
    /* scalarIn = { address, length } -> scalarOut = { handle }. The caller's own memory as an UNMAPPED buffer: whole
     * 16 KiB pages that it may write, wired until the buffer is freed and nothing maps it any more. Only for the task
     * that opened the connection. Old kernels answer kIOReturnUnsupported. */
    MALUM_MALI_BO_IMPORT_MEMORY = 0x119u,
    /* Privileged. scalarIn = { sequence of the last swap seen or 0, timeout_us } -> scalarOut = { surface_id, sequence }
     * of the newest swap that IOMobileFramebuffer accepted for the desktop's layer. Waits until there is one other than
     * the last seen. kIOReturnTimeout: none yet, ask again. */
    MALUM_MALI_WAIT_SWAP = 0x11Au,
};

enum {
    MALUM_MALI_CANCEL = 0,
    MALUM_MALI_GPU_DONE = 1,
    MALUM_MALI_CPU_DONE = 2,
    /* Fixed CPU planes for the compositor. MALUM_FB_PRIMARY maps the visible plane at map time. */
    MALUM_MALI_MAP_PLANE0 = 0xF00u,
    MALUM_MALI_MAP_PLANE1 = 0xF01u,
};

enum MalumMaliInfoFlags {
    MALUM_MALI_FLAG_ONLINE = 1u << 0,
    MALUM_MALI_FLAG_L2_READY = 1u << 1,
    MALUM_MALI_FLAG_FW_BOOTED = 1u << 2,
    MALUM_MALI_FLAG_FW_PING_OK = 1u << 3,
    MALUM_MALI_FLAG_MULTI_AS = 1u << 5,
    MALUM_MALI_FLAG_TILER_HEAP = 1u << 6,
    MALUM_MALI_FLAG_CS_CALL = 1u << 7,
    MALUM_MALI_FLAG_IRQ_ACTIVE = 1u << 8,
    MALUM_MALI_FLAG_GPU_RESET = 1u << 9,
    MALUM_MALI_FLAG_PANTHOR_VM = 1u << 10,
};

enum MalumMaliSubmitFlags {
    /* Request high-priority CSG slot (restricted to privileged scanout/WindowServer callers). */
    MALUM_MALI_SUBMIT_HIGH_PRIO = 1u << 0,
    MALUM_MALI_SUBMIT_VALID_FLAGS = MALUM_MALI_SUBMIT_HIGH_PRIO,
};

enum MalumMaliBoFlags {
    /* GPU executable (mapped GPU RX; CPU writes require MALUM_MALI_BO_SYNC clean before submit). */
    MALUM_MALI_BO_EXEC = 1u << 0,
    /* GPU/CPU non-cacheable mapping (Write-Through / Non-Cacheable). */
    MALUM_MALI_BO_UNCACHED = 1u << 1,
    /* Do not auto-assign or map a GPU VA; client manages mappings via MALUM_MALI_VM_BIND. */
    MALUM_MALI_BO_UNMAPPED = 1u << 2,
    /* Allocate/map CPU pages as Write-Combined (kIOMapWriteCombineCache, default for Panthor non-WB BOs). */
    MALUM_MALI_BO_WC = 1u << 3,
    MALUM_MALI_BO_VALID_FLAGS = MALUM_MALI_BO_EXEC | MALUM_MALI_BO_UNCACHED | MALUM_MALI_BO_UNMAPPED |
        MALUM_MALI_BO_WC,
};

enum MalumMaliVmBindFlags {
    MALUM_MALI_BIND_READONLY = 1u << 0,
    MALUM_MALI_BIND_NOEXEC = 1u << 1,
    MALUM_MALI_BIND_UNCACHED = 1u << 2,
    MALUM_MALI_BIND_VALID_FLAGS = MALUM_MALI_BIND_READONLY | MALUM_MALI_BIND_NOEXEC |
        MALUM_MALI_BIND_UNCACHED,
};

enum MalumMaliSurfaceWriteStep {
    MALUM_MALI_SURFACE_WRITE_END = 0u,
    MALUM_MALI_SURFACE_WRITE_BEGIN = 1u,
};

enum MalumMaliSyncOp {
    MALUM_MALI_SYNC_CLEAN_FOR_GPU = 0u,
    MALUM_MALI_SYNC_INV_FOR_CPU = 1u,
    MALUM_MALI_SYNC_CLEAN_INV = 2u,
};

typedef struct {
    uint32_t abi_version;
    uint32_t flags;
    uint32_t gpu_id;
    uint32_t csf_id;
    uint32_t fw_version;
    uint32_t l2_bytes;
    uint32_t va_bits;
    uint32_t pa_bits;
    uint32_t shader_cores;
    uint32_t reserved0;
    uint64_t shader_present;
    uint64_t submit_count;
    uint64_t fault_count;
} MalumMaliInfo;

typedef struct {
    uint32_t gpu_id;
    uint32_t gpu_rev;
    uint32_t csf_id;
    uint32_t l2_features;
    uint32_t tiler_features;
    uint32_t mem_features;
    uint32_t mmu_features;
    uint32_t thread_features;
    uint32_t max_threads;
    uint32_t thread_max_workgroup_size;
    uint32_t thread_max_barrier_size;
    uint32_t coherency_features;
    uint32_t texture_features[4];
    uint32_t as_present;
    uint32_t core_features;
    uint32_t csg_slot_count;
    uint32_t cs_slot_count;
    uint32_t cs_reg_count;
    uint32_t scoreboard_slot_count;
    uint32_t unpreserved_cs_reg_count;
    uint32_t fw_version;
    uint64_t shader_present;
    uint64_t l2_present;
    uint64_t tiler_present;
    uint64_t user_va_range;
    uint64_t memory_bytes;
} MalumMaliPanthorInfo;

typedef struct {
    uint32_t bo_handle; /* 0 = UNMAP [gpu_va, gpu_va + size_bytes), nonzero = MAP bo_handle */
    uint32_t flags;     /* MalumMaliVmBindFlags */
    uint64_t bo_offset; /* 4 KiB aligned */
    uint64_t gpu_va;    /* 4 KiB aligned, in [0x1000, user_va_range) */
    uint64_t size_bytes;
} MalumMaliVmBind;

typedef struct {
    uint32_t handle;
    uint32_t width;
    uint32_t height;
    uint32_t stride;
    uint64_t size_bytes;
} MalumMaliFbBoOut;

typedef struct {
    uint32_t flags;
    uint32_t timeout_us;
    uint64_t cs_gpu_va;
    uint32_t cs_size;
    uint32_t latest_flush;
} MalumMaliStreamSubmit;

typedef struct {
    uint32_t surface_id;
    uint32_t step; /* MalumMaliSurfaceWriteStep */
} MalumMaliSurfaceWriting;

typedef struct {
    uint32_t count;
    uint32_t timeout_us;
    uint32_t surface_ids[MALUM_MALI_MAX_WAIT_SURFACES];
} MalumMaliSurfaceWait;

static inline uint32_t malum_mali_pack_csif(uint32_t cs_regs, uint32_t sbs, uint32_t csg_slots,
                                            uint32_t kernel_regs) {
    return (cs_regs & 0xFFu) | ((sbs & 0xFFu) << 8) | ((csg_slots & 0xFFu) << 16) |
           ((kernel_regs & 0xFFu) << 24);
}
static inline uint32_t malum_mali_csif_regs(uint32_t packed) {
    return packed & 0xFFu;
}
static inline uint32_t malum_mali_csif_sbs(uint32_t packed) {
    return (packed >> 8) & 0xFFu;
}
static inline uint32_t malum_mali_csif_csg_slots(uint32_t packed) {
    return (packed >> 16) & 0xFFu;
}
static inline uint32_t malum_mali_csif_kernel_regs(uint32_t packed) {
    return (packed >> 24) & 0xFFu;
}

#ifdef __cplusplus
#define MALUM_MALI_CHECK static_assert
#else
#define MALUM_MALI_CHECK _Static_assert
#endif
MALUM_MALI_CHECK(sizeof(MalumMaliInfo) == 64u, "MalumMaliInfo ABI size");
MALUM_MALI_CHECK(__builtin_offsetof(MalumMaliInfo, shader_present) == 40u,
                 "MalumMaliInfo shader_present offset");
MALUM_MALI_CHECK(sizeof(MalumMaliPanthorInfo) == 136u, "MalumMaliPanthorInfo ABI size");
MALUM_MALI_CHECK(__builtin_offsetof(MalumMaliPanthorInfo, shader_present) == 96u,
                 "MalumMaliPanthorInfo shader_present offset");
MALUM_MALI_CHECK(sizeof(MalumMaliVmBind) == 32u, "MalumMaliVmBind ABI size");
MALUM_MALI_CHECK(sizeof(MalumMaliFbBoOut) == 24u, "MalumMaliFbBoOut ABI size");
MALUM_MALI_CHECK(sizeof(MalumMaliStreamSubmit) == 24u, "MalumMaliStreamSubmit ABI size");
MALUM_MALI_CHECK(sizeof(MalumMaliSurfaceWriting) == 8u, "MalumMaliSurfaceWriting ABI size");
MALUM_MALI_CHECK(sizeof(MalumMaliSurfaceWait) == 136u, "MalumMaliSurfaceWait ABI size");
#undef MALUM_MALI_CHECK

#ifdef __cplusplus
}
#endif
