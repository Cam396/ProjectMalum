// SPDX-License-Identifier: MIT
#include "rk3588_mali_csf_proto.hpp"
#include "rk3588_mali_sync.hpp"
#include "rk3588_mali_queue.hpp"
#include "rk3588_mali_uapi.h"
#include "rk3588_graphics_kpi.hpp"

namespace malum::rk3588_hdmi {
bool scanout_job_begin(uintptr_t owner) noexcept;
void scanout_job_end(uintptr_t owner, bool success) noexcept;
bool seal_scanout(uintptr_t owner, uint64_t ticket) noexcept;
bool finish_picture(uintptr_t owner, uint64_t ticket, uint32_t action, uint32_t sid, bool queued) noexcept;
} // namespace malum::rk3588_hdmi

namespace malum::rk3588_mali {

bool csf_ready() noexcept;
uint64_t csf_reset_count() noexcept;

namespace {

inline constexpr uint32_t kMaxSurfaceWaitUs = 100000u; /* 100 ms bounded wait */

IOLock *g_sync_lock = nullptr;
IOSurfaceRoot *g_sync_surface_root = nullptr;
SurfaceWriteTracker g_tracker{};

IOLock *ensure_sync_lock() noexcept {
    if (IOLock *existing = __atomic_load_n(&g_sync_lock, __ATOMIC_ACQUIRE)) return existing;
    IOLock *created = kpi_IOLockAlloc();
    if (!created) return nullptr;
    IOLock *expected = nullptr;
    if (__atomic_compare_exchange_n(&g_sync_lock, &expected, created, false, __ATOMIC_ACQ_REL,
                                    __ATOMIC_ACQUIRE)) {
        return created;
    }
    kpi_IOLockFree(created);
    return expected;
}

bool caller_owns_surface(uint32_t surface_id, task_t task) noexcept {
    if (!surface_id || !task) return false;
    IOSurfaceRoot *root = __atomic_load_n(&g_sync_surface_root, __ATOMIC_ACQUIRE);
    if (!root) {
        OSDictionary *match = kpi_IOService_serviceMatching("IOSurfaceRoot", nullptr);
        if (!match) return false;
        IOService *svc = kpi_IOService_copyMatchingService(match);
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(match));
        if (!svc) return false;
        IOSurfaceRoot *expected = nullptr;
        auto *cand = reinterpret_cast<IOSurfaceRoot *>(svc);
        if (!__atomic_compare_exchange_n(&g_sync_surface_root, &expected, cand, false, __ATOMIC_ACQ_REL,
                                         __ATOMIC_ACQUIRE)) {
            kpi_OSObject_release(reinterpret_cast<const OSObject *>(svc));
            root = expected;
        } else {
            root = cand;
        }
    }
    IOSurface *surf = kpi_IOSurfaceRoot_lookupSurface(root, surface_id, task);
    if (!surf) return false;
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(surf));
    return true;
}

} // namespace

IOReturn surface_writing(uintptr_t owner, task_t task, uint32_t surface_id, uint32_t step) noexcept {
    if (!owner || !surface_id || step > MALUM_MALI_SURFACE_WRITE_BEGIN) return kIOReturnBadArgument;
    IOLock *lock = ensure_sync_lock();
    if (!lock) return kIOReturnNoMemory;
    if (step == MALUM_MALI_SURFACE_WRITE_BEGIN && !caller_owns_surface(surface_id, task)) {
        return kIOReturnNotFound;
    }

    kpi_IOLockLock(lock);
    IOReturn rc = kIOReturnSuccess;
    if (step == MALUM_MALI_SURFACE_WRITE_BEGIN) {
        rc = g_tracker.begin(owner, surface_id) ? kIOReturnSuccess : kIOReturnBusy;
    } else {
        if (g_tracker.end(owner, surface_id)) {
            kpi_IOLockWakeup(lock, &g_tracker, false);
        } else {
            rc = kIOReturnNotFound;
        }
    }
    kpi_IOLockUnlock(lock);
    return rc;
}

IOReturn surface_wait(const uint32_t *surface_ids, uint32_t count, uint32_t timeout_us) noexcept {
    if (count == 0u) return kIOReturnSuccess;
    if (!surface_ids || count > MALUM_MALI_MAX_WAIT_SURFACES) return kIOReturnBadArgument;
    IOLock *lock = ensure_sync_lock();
    if (!lock) return kIOReturnNoMemory;

    const uint32_t clamped_us =
        (timeout_us == 0u || timeout_us > kMaxSurfaceWaitUs) ? kMaxSurfaceWaitUs : timeout_us;
    uint64_t delta = 0ULL;
    kpi_nanoseconds_to_absolutetime(static_cast<uint64_t>(clamped_us) * 1000ULL, &delta);
    const uint64_t deadline = kpi_mach_absolute_time() + delta;

    kpi_IOLockLock(lock);
    IOReturn rc = kIOReturnSuccess;
    while (g_tracker.any_busy(surface_ids, count)) {
        if (kpi_mach_absolute_time() >= deadline) {
            rc = kIOReturnTimeout;
            break;
        }
        (void)kpi_IOLockSleepDeadline(lock, &g_tracker, deadline, kThreadUnint);
    }
    kpi_IOLockUnlock(lock);
    return rc;
}

void surface_writer_gone(uintptr_t owner) noexcept {
    if (!owner) return;
    IOLock *lock = __atomic_load_n(&g_sync_lock, __ATOMIC_ACQUIRE);
    if (!lock) return;
    kpi_IOLockLock(lock);
    if (g_tracker.drop_owner(owner) != 0u) {
        kpi_IOLockWakeup(lock, &g_tracker, false);
    }
    kpi_IOLockUnlock(lock);
}

/* g_vm_lock protects admission and the lifetime of every client mapping, including indirect
 * references that the stream ABI does not enumerate. UNMAP and heap destruction sleep with
 * this lock released. Mapped BO close detaches the handle, as for synchronous streams. */
IOLock *vm_lock() noexcept;
bool vm_ensure_ready() noexcept;
bool stream_mapped_locked(uintptr_t owner, const MalumMaliStreamSubmit &req) noexcept;
IOReturn run_pinned_submit(uintptr_t, uint32_t, const uint32_t *, uint32_t, uint64_t, uint32_t,
                           const JobPayload &, uint32_t, bool, uint64_t &, uint32_t &) noexcept;

static bool valid_stream(const MalumMaliStreamSubmit &req) noexcept {
    return !(req.flags & ~static_cast<uint32_t>(MALUM_MALI_SUBMIT_VALID_FLAGS)) &&
           req.cs_gpu_va >= kMaliPageSize && req.cs_gpu_va < kPanthorUserVaRange && !(req.cs_gpu_va & 7ULL) &&
           req.cs_size && !(req.cs_size & 7u) && req.cs_size <= MALUM_MALI_MAX_CALL_BYTES &&
           req.cs_size <= kPanthorUserVaRange - req.cs_gpu_va;
}

IOReturn submit_stream(uintptr_t owner, const MalumMaliStreamSubmit &req, uint32_t priority,
                       uint64_t &out_seqno, uint32_t &out_elapsed_us) noexcept {
    if (!csf_ready()) return kIOReturnNotReady;
    if (!owner || !valid_stream(req)) return kIOReturnBadArgument;
    const uint32_t timeout =
        (req.timeout_us == 0u || req.timeout_us > MALUM_MALI_MAX_TIMEOUT_US) ? 5000000u : req.timeout_us;
    return run_pinned_submit(owner, priority, nullptr, 0u, req.cs_gpu_va, req.cs_size,
                             {nullptr, 0u, req.cs_gpu_va, req.cs_size, req.latest_flush}, timeout, false,
                             out_seqno, out_elapsed_us);
}

namespace {
StreamRing fifo{};
bool started = false;

uint64_t stream_deadline() noexcept {
    uint64_t delta = 0;
    kpi_nanoseconds_to_absolutetime(6000000000ULL, &delta);
    return kpi_mach_absolute_time() + delta;
}

void stream_worker(void *) noexcept {
    IOLock *lock = vm_lock();
    for (;;) {
        kpi_IOLockLock(lock);
        while (!fifo.busy(fifo.owner))
            kpi_IOLockSleep(lock, &fifo.submitted, kThreadUnint);
        const auto entry = fifo.front();
        const uintptr_t owner = fifo.owner;
        const bool run = !fifo.closing && !fifo.lost && entry.resets == csf_reset_count();
        kpi_IOLockUnlock(lock);
        uint64_t seq = 0;
        uint32_t elapsed = 0;
        /* A refused flip loses only its picture. */
        const bool accepted =
            run && entry.flip &&
            rk3588_hdmi::finish_picture(owner, entry.flip, MALUM_MALI_GPU_DONE, entry.sid, true);
        const bool ok =
            run && (entry.flip || submit_stream(owner, entry.stream, 1u, seq, elapsed) == kIOReturnSuccess);
        if (entry.tracked) rk3588_hdmi::scanout_job_end(owner, ok);
        kpi_IOLockLock(lock);
        fifo.retire(ok, accepted);
        kpi_IOLockWakeup(lock, &fifo.completed, false);
        kpi_IOLockUnlock(lock);
        // A final release can run the client destructor, which takes the VM lock.
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(owner));
    }
}
} // namespace

bool streams_busy_locked(uintptr_t owner) noexcept {
    return fifo.busy(owner);
}

bool wait_streams_locked(uintptr_t owner) noexcept {
    if (!fifo.busy(owner)) return true;
    const uint64_t deadline = stream_deadline();
    while (fifo.busy(owner)) {
        if (kpi_mach_absolute_time() >= deadline) return false;
        kpi_IOLockSleepDeadline(vm_lock(), &fifo.completed, deadline, kThreadUnint);
    }
    return true;
}

bool stop_streams(uintptr_t owner) noexcept {
    IOLock *lock = vm_lock();
    if (!lock) return true;
    kpi_IOLockLock(lock);
    if (fifo.owner == owner) fifo.stop();
    const bool drained = wait_streams_locked(owner);
    kpi_IOLockUnlock(lock);
    return drained;
}

IOReturn stream_method(uintptr_t owner, const bool *closing, uint32_t op,
                       IOExternalMethodArguments &a) noexcept {
    // The service must check scanout privileges and supply its own client identity.
    if (op != MALUM_MALI_FIFO_FLIP && (op < MALUM_MALI_FIFO_OPEN || op > MALUM_MALI_FIFO_CLOSE))
        return kIOReturnUnsupported;
    const bool negotiate = op == MALUM_MALI_FIFO_OPEN && a.scalarInputCount == 1;
    const unsigned inputs = op == MALUM_MALI_FIFO_OPEN   ? unsigned(negotiate)
                            : op == MALUM_MALI_FIFO_WAIT ? 2
                            : op == MALUM_MALI_FIFO_FLIP ? 3
                                                         : 1;
    const unsigned outputs = op == MALUM_MALI_FIFO_CLOSE  ? 0
                             : op == MALUM_MALI_FIFO_WAIT ? (a.scalarOutputCount >= 3 ? 3 : 2)
                                                          : 1;
    if (a.scalarInputCount != inputs || (inputs && !a.scalarInput) ||
        (outputs && (!a.scalarOutput || a.scalarOutputCount < outputs)))
        return kIOReturnBadArgument;
    if (negotiate && a.scalarInput[0] != MALUM_MALI_FIFO_FLIP) return kIOReturnUnsupported;
    MalumMaliStreamSubmit req{};
    if (op == MALUM_MALI_FIFO_SUBMIT) {
        if (!a.structureInput || a.structureInputSize != sizeof(req)) return kIOReturnBadArgument;
        mem_copy(&req, a.structureInput, sizeof(req));
        if (!valid_stream(req)) return kIOReturnBadArgument;
    }
    if (op == MALUM_MALI_FIFO_FLIP && (!a.scalarInput[1] || a.scalarInput[2] > UINT32_MAX))
        return kIOReturnBadArgument;
    if (!vm_ensure_ready()) return kIOReturnNoMemory;
    IOLock *lock = vm_lock();
    kpi_IOLockLock(lock);
    IOReturn rc = kIOReturnSuccess;
    if (__atomic_load_n(closing, __ATOMIC_ACQUIRE))
        rc = kIOReturnAborted;
    else if (op == MALUM_MALI_FIFO_OPEN) {
        if (!started) started = kpi_IOCreateThread(stream_worker, nullptr) != nullptr;
        if (!started)
            rc = kIOReturnNoMemory;
        else if (!fifo.open(owner))
            rc = kIOReturnBusy;
        else
            a.scalarOutput[0] = fifo.session;
    } else if (!fifo.owns(owner, a.scalarInput[0]))
        rc = kIOReturnNotFound;
    else if (op == MALUM_MALI_FIFO_SUBMIT || op == MALUM_MALI_FIFO_FLIP) {
        const bool flip = op == MALUM_MALI_FIFO_FLIP;
        if (fifo.lost || fifo.closing || !csf_ready())
            rc = kIOReturnAborted;
        else if (!fifo.room())
            rc = kIOReturnBusy;
        else if (flip ? !rk3588_hdmi::seal_scanout(owner, a.scalarInput[1])
                      : !stream_mapped_locked(owner, req))
            rc = kIOReturnNotFound;
        else {
            kpi_OSObject_retain(reinterpret_cast<const OSObject *>(owner));
            const bool wake = !fifo.busy(owner);
            a.scalarOutput[0] = fifo.push({req, !flip && rk3588_hdmi::scanout_job_begin(owner),
                                           csf_reset_count(), flip ? a.scalarInput[1] : 0u,
                                           flip ? static_cast<uint32_t>(a.scalarInput[2]) : 0u});
            if (wake) kpi_IOLockWakeup(lock, &fifo.submitted, true);
        }
    } else if (op == MALUM_MALI_FIFO_WAIT) {
        const uint64_t fence = a.scalarInput[1], deadline = stream_deadline();
        if (!fence || fence > fifo.submitted) rc = kIOReturnBadArgument;
        while (rc == kIOReturnSuccess && fifo.completed < fence) {
            if (kpi_mach_absolute_time() >= deadline) {
                rc = kIOReturnTimeout;
                break;
            }
            kpi_IOLockSleepDeadline(lock, &fifo.completed, deadline, kThreadUnint);
            if (!fifo.owns(owner, a.scalarInput[0])) rc = kIOReturnAborted;
        }
        if (rc == kIOReturnSuccess) {
            a.scalarOutput[0] = fifo.completed;
            a.scalarOutput[1] = fifo.lost;
            if (outputs == 3) a.scalarOutput[2] = fifo.flipped(fence) ? fence : 0;
        }
    } else if (fifo.busy(owner))
        rc = kIOReturnBusy;
    else
        fifo.stop();
    if (rc == kIOReturnSuccess) a.scalarOutputCount = outputs;
    kpi_IOLockUnlock(lock);
    return rc;
}

} // namespace malum::rk3588_mali
