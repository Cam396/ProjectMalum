// SPDX-License-Identifier: MIT
#pragma once
/* Multi-slot Mali-G610 CSF scheduler: isolates clients across hardware AS1..AS7 & CSG0..CSG6.
 *
 * Invariants:
 *   1. Each hardware slot s in [0, num_slots) binds one client's page tables to AS(s+1) and runs
 *      one group on CSG(s). A slot's AS changes only after CSG(s) termination is confirmed.
 *   2. Multiple clients occupy distinct hardware slots concurrently. While another slot is busy,
 *      each waiting slot periodically queries CSG_STATUS_UPDATE and does not charge intervals
 *      where CS_STATUS_REQ_RESOURCE shows an ungranted requested resource against its own timeout.
 *      A fixed total-wait cap prevents mutual resource deadlocks, and an unresponsive status query
 *      charges time normally. Single-slot runs never poll status.
 *   3. A job that faults or times out is contained on its own slot before run() returns (Level-1);
 *      other active slots continue unaffected.
 *   4. Unresponsive CSG/AS hardware or a GPU_IRQ_FAULT escalates to Level-2 full GPU reset and
 *      firmware reload. If reset succeeds, all slots are cleared and service resumes; if reset
 *      fails, lost() latches permanently and unconfirmed address spaces keep their memory quarantined.
 *   5. Client memory returns to the system only with DeviceDone from revoke() or evict().
 *
 * Lock hierarchy (strict DAG, no cycles):
 *   - Scheduler path: sched_lock -> space_lock (neither lock is held while waiting for GPU jobs or OOM)
 *   - VM path:        g_vm_lock  -> space_lock (revoke() / tables_changed() never take sched_lock)
 */

#include "device_memory.hpp"

#include <stdint.h>

namespace malum::rk3588_mali {

struct Space {
    uintptr_t owner; /* nonzero */
    uint64_t root_pa;
    uint8_t *ring_va;         /* client's 4 KiB kernel ring buffer (mapped GPU-RO) */
    volatile uint64_t *fence; /* client's 4 KiB sync fence page (mapped GPU-RW) */
    bool ctrl_cached;         /* true for High-DRAM copyback pages requiring dc cvac/civac */
    uint32_t priority;        /* 0 = normal app, 1 = privileged high priority (WindowServer) */
};

struct JobPayload {
    const uint64_t *cmds; /* non-null for inline MALUM_MALI_SUBMIT_CSF (0x105) */
    uint32_t cmd_count;
    uint64_t call_va; /* nonzero for MALUM_MALI_SUBMIT_CALL (0x108) / SUBMIT_STREAM (0x10E) */
    uint32_t call_size;
    uint32_t latest_flush = 0u; /* 0 = unconditional L2+LSC+Other cache flush before CALL */
};

enum class JobState : uint8_t { Running, Done, Fault, PageFault, TilerOom, GpuFault };

enum class JobResult : uint8_t {
    Done,
    Faulted,
    TimedOut,
    Reset,   /* aborted by a concurrent Level-2 GPU reset triggered by another slot */
    Refused, /* never reached the GPU, which is out of service or failed to bind a slot */
};

template <typename Hw, uint32_t kMaxSlots = 7u> class MaliScheduler {
  public:
    static_assert(kMaxSlots >= 1u && kMaxSlots <= 7u);

    constexpr MaliScheduler() noexcept = default;

    Hw &hw() noexcept { return hw_; }

    void configure_slots(uint32_t count) noexcept {
        if (count == 0u) count = 1u;
        if (count > kMaxSlots) count = kMaxSlots;
        num_slots_ = count;
    }

    uint32_t slot_count() const noexcept { return num_slots_; }
    bool lost() const noexcept { return __atomic_load_n(&lost_, __ATOMIC_ACQUIRE); }
    uint64_t reset_count() const noexcept { return __atomic_load_n(&reset_count_, __ATOMIC_RELAXED); }

    /* Total time with at least one busy slot. Takes no lock, so it can be a few microseconds off. */
    uint64_t busy_us() noexcept {
        const uint64_t clock = __atomic_load_n(&busy_clock_, __ATOMIC_ACQUIRE);
        return (clock & 1u) ? ((clock >> 1) + hw_.now_us()) & (UINT64_MAX >> 1) : clock >> 1;
    }

    JobResult run(const Space &space, const JobPayload &job, uint32_t timeout_us,
                  uint32_t &elapsed_us) noexcept {
        elapsed_us = 0u;
        if (!space.owner || !space.root_pa || !space.fence) return JobResult::Refused;

        const uint64_t start = hw_.now_us();
        uint32_t slot = kNoSlot;
        uint64_t acquire_relaxed_us = 0u;
        if (!acquire_and_submit(space, job, start, timeout_us, acquire_relaxed_us, slot, elapsed_us)) {
            return (elapsed_us >= timeout_us && !lost()) ? JobResult::TimedOut : JobResult::Refused;
        }

        const uint64_t max_total_us = static_cast<uint64_t>(timeout_us) + Hw::kMaxResourceWaitUs;
        const uint32_t quarter = timeout_us < 4u ? 1u : timeout_us / 4u;
        const uint32_t interval = quarter < Hw::kStatusPollIntervalUs ? quarter : Hw::kStatusPollIntervalUs;
        uint64_t previous = start, waited = 0, charged = 0, segment = 0;
        uint64_t fallback = acquire_relaxed_us;
        bool last_waiting = false;

        for (;;) {
            if (__atomic_load_n(&slots_[slot].aborted, __ATOMIC_ACQUIRE)) {
                hw_.lock_sched();
                set_slot_busy_locked(slot, false);
                slots_[slot].aborted = false;
                wake_busy_slots_locked(slot);
                hw_.unlock_sched();
                return JobResult::Reset;
            }

            JobState state = hw_.poll(slot, space);
            const uint64_t now = hw_.now_us();
            // Use the bounded wait step if the timer stalls, even after a successful tick.
            waited += now == previous ? fallback : now - previous;
            previous = now;
            fallback = 0;
            const bool other = state == JobState::Running && has_other_busy(slot);
            const uint64_t dt = waited - segment;
            if (!other) {
                if (!last_waiting) charged += dt;
                last_waiting = false;
                segment = waited;
            } else if (waited < max_total_us &&
                       (dt >= interval || (!last_waiting && charged + dt >= timeout_us))) {
                bool waiting = false;
                const bool valid = hw_.query_waiting_for_resource(slot, waiting);
                const uint64_t after = hw_.now_us();
                waited += after - previous;
                previous = after;
                if (!valid || (!last_waiting && !waiting)) charged += waited - segment;
                last_waiting = valid && waiting;
                segment = waited;
                // The fence or a fault can arrive while waiting for the firmware ACK.
                if (__atomic_load_n(&slots_[slot].aborted, __ATOMIC_ACQUIRE)) continue;
                state = hw_.poll(slot, space);
            }
            elapsed_us = waited < UINT32_MAX ? static_cast<uint32_t>(waited) : UINT32_MAX;
            const bool expired = waited >= max_total_us || charged >= timeout_us;

            if (state == JobState::Done) {
                hw_.lock_sched();
                set_slot_busy_locked(slot, false);
                const bool was_aborted = slots_[slot].aborted;
                slots_[slot].aborted = false;
                wake_busy_slots_locked(slot);
                hw_.unlock_sched();
                return was_aborted ? JobResult::Reset : JobResult::Done;
            }

            if (state == JobState::TilerOom) {
                if (expired) return finish_fault_or_timeout(slot, JobState::Running, elapsed_us);
                fallback = Hw::kRelaxUs;
                if (hw_.handle_tiler_oom(slot, space)) continue;
                /* Invalid tiler OOM state from client -> contain slot as Fault. */
                return finish_fault_or_timeout(slot, JobState::Fault, elapsed_us);
            }

            if (state == JobState::GpuFault) {
                hw_.report(slot, state, elapsed_us);
                hw_.lock_sched();
                /* Every waiting client sees the same fault. The first one resets the GPU, the others only let go. */
                const bool resetting = slots_[slot].aborted;
                set_slot_busy_locked(slot, false);
                slots_[slot].aborted = false;
                if (!resetting) (void)recover_gpu_locked();
                hw_.unlock_sched();
                return resetting ? JobResult::Reset : JobResult::Faulted;
            }

            if (state != JobState::Running) {
                return finish_fault_or_timeout(slot, state, elapsed_us);
            }

            if (expired) return finish_fault_or_timeout(slot, state, elapsed_us);

            uint64_t rem = max_total_us - waited;
            const uint64_t pending = waited - segment;
            if (!last_waiting && timeout_us - charged - pending < rem) rem = timeout_us - charged - pending;
            if (other && interval - pending < rem) rem = interval - pending;
            const uint32_t slept = hw_.wait_step(slot, space, static_cast<uint32_t>(rem));
            fallback = slept ? slept : Hw::kRelaxUs;
        }
    }

    /* Client is closing: wait for any in-flight job, stop its CSG, unload its AS. */
    DeviceDone evict(uintptr_t owner) noexcept {
        if (!owner) return DeviceDone::when(true);
        constexpr uint64_t kEvictWaitLimitUs = 5000000ULL;
        for (uint64_t waited = 0u; waited <= kEvictWaitLimitUs; waited += Hw::kRelaxUs) {
            hw_.lock_sched();
            if (__atomic_load_n(&reset_pending_, __ATOMIC_ACQUIRE)) {
                hw_.unlock_sched();
                hw_.relax();
                continue;
            }
            const uint32_t slot = find_owner_locked(owner);
            if (slot == kNoSlot) {
                hw_.drop_suspended(owner);
                hw_.unlock_sched();
                return DeviceDone::when(true);
            }
            if (slots_[slot].busy) {
                hw_.unlock_sched();
                hw_.relax();
                continue;
            }
            if (!lost()) {
                if (!contain_slot_locked(slot, false)) {
                    (void)recover_gpu_locked();
                }
            }
            hw_.drop_suspended(owner);
            const bool still_loaded = is_owner_loaded(owner);
            hw_.unlock_sched();
            return DeviceDone::when(!still_loaded);
        }
        return DeviceDone::when(!is_owner_loaded(owner));
    }

    /* Pages were removed from `owner`'s page tables. Safe to call under g_vm_lock (never takes sched_lock). */
    DeviceDone revoke(uintptr_t owner) noexcept {
        if (!owner) return DeviceDone::when(true);
        hw_.lock_space();
        bool ok = true;
        for (uint32_t s = 0u; s < num_slots_; ++s) {
            if (slots_[s].owner == owner) {
                if (!hw_.flush_space(s)) {
                    ok = false;
                    __atomic_store_n(&slots_[s].flush_failed, true, __ATOMIC_RELEASE);
                }
            }
        }
        hw_.unlock_space();
        return DeviceDone::when(ok);
    }

    /* Pages were added to `owner`'s page tables. Safe to call under g_vm_lock (never takes sched_lock). */
    void tables_changed(uintptr_t owner) noexcept {
        if (!owner) return;
        hw_.lock_space();
        for (uint32_t s = 0u; s < num_slots_; ++s) {
            if (slots_[s].owner == owner) {
                __atomic_store_n(&slots_[s].tables_changed, true, __ATOMIC_RELEASE);
            }
        }
        hw_.unlock_space();
    }

    /* Trigger an explicit Level-2 GPU reset & FW reload (e.g. from watchdog or recovery path). */
    bool force_reset() noexcept {
        hw_.lock_sched();
        const bool ok =
            !lost() && !__atomic_load_n(&reset_pending_, __ATOMIC_ACQUIRE) && recover_gpu_locked();
        hw_.unlock_sched();
        return ok;
    }

  private:
    static constexpr uint32_t kNoSlot = 0xFFFFFFFFu;

    struct Slot {
        uintptr_t owner = 0u; /* written under sched_lock + space_lock; read under space_lock */
        uint64_t root_pa = 0ULL;
        uint32_t priority = 0u;
        bool started = false;
        bool busy = false;
        bool tables_changed = false;
        bool flush_failed = false;
        bool aborted = false;
        uint64_t last_used_seq = 0ULL;
    };

    void lose() noexcept { __atomic_store_n(&lost_, true, __ATOMIC_RELEASE); }

    void set_slot_busy_locked(uint32_t s, bool busy) noexcept {
        slots_[s].busy = busy;
        const uint32_t mask = __atomic_load_n(&busy_mask_, __ATOMIC_RELAXED);
        const uint32_t next = busy ? (mask | (1u << s)) : (mask & ~(1u << s));
        if (!mask != !next) {
            const uint64_t total = __atomic_load_n(&busy_clock_, __ATOMIC_RELAXED) >> 1, now = hw_.now_us();
            __atomic_store_n(&busy_clock_, next ? (total - now) << 1 | 1u : (total + now) << 1,
                             __ATOMIC_RELEASE);
        }
        __atomic_store_n(&busy_mask_, next, __ATOMIC_RELEASE);
    }

    bool has_other_busy(uint32_t self_slot) const noexcept {
        return (__atomic_load_n(&busy_mask_, __ATOMIC_ACQUIRE) & ~(1u << self_slot)) != 0u;
    }

    void wake_busy_slots_locked(uint32_t except_slot) noexcept {
        for (uint32_t i = 0u; i < num_slots_; ++i) {
            if (i != except_slot && slots_[i].busy) hw_.wake_slot(i);
        }
    }

    uint32_t find_owner_locked(uintptr_t owner) const noexcept {
        for (uint32_t s = 0u; s < num_slots_; ++s) {
            if (slots_[s].owner == owner) return s;
        }
        return kNoSlot;
    }

    bool is_owner_loaded(uintptr_t owner) noexcept {
        hw_.lock_space();
        bool found = false;
        for (uint32_t s = 0u; s < num_slots_; ++s) {
            if (slots_[s].owner == owner) {
                found = true;
                break;
            }
        }
        hw_.unlock_space();
        return found;
    }

    uint32_t pick_victim_locked() const noexcept {
        uint32_t best = kNoSlot;
        for (uint32_t s = 0u; s < num_slots_; ++s) {
            if (slots_[s].busy) continue;
            if (slots_[s].owner == 0u) return s;
            if (best == kNoSlot || slots_[s].priority < slots_[best].priority ||
                (slots_[s].priority == slots_[best].priority &&
                 slots_[s].last_used_seq < slots_[best].last_used_seq)) {
                best = s;
            }
        }
        return best;
    }

    bool acquire_and_submit(const Space &space, const JobPayload &job, uint64_t start, uint32_t timeout_us,
                            uint64_t &relaxed_us, uint32_t &out_slot, uint32_t &elapsed_us) noexcept {
        for (uint32_t reset_retries = 0u;;) {
            hw_.lock_sched();
            if (lost()) {
                hw_.unlock_sched();
                return false;
            }
            if (__atomic_load_n(&reset_pending_, __ATOMIC_ACQUIRE)) {
                hw_.unlock_sched();
                const uint64_t waited = hw_.now_us() - start;
                elapsed_us = waited < UINT32_MAX ? static_cast<uint32_t>(waited) : UINT32_MAX;
                if (waited >= timeout_us || relaxed_us >= timeout_us) return false;
                hw_.relax();
                relaxed_us += Hw::kRelaxUs;
                continue;
            }

            uint32_t s = find_owner_locked(space.owner);
            if (s != kNoSlot && slots_[s].busy) {
                /* Same client already has a job in flight: preserve per-client FIFO ordering. */
                hw_.unlock_sched();
                const uint64_t waited = hw_.now_us() - start;
                elapsed_us = waited < UINT32_MAX ? static_cast<uint32_t>(waited) : UINT32_MAX;
                if (waited >= timeout_us || relaxed_us >= timeout_us) return false;
                hw_.relax();
                relaxed_us += Hw::kRelaxUs;
                continue;
            }

            if (s == kNoSlot) {
                s = pick_victim_locked();
                if (s == kNoSlot) {
                    /* All hardware slots are currently busy with other clients. */
                    hw_.unlock_sched();
                    const uint64_t waited = hw_.now_us() - start;
                    elapsed_us = waited < UINT32_MAX ? static_cast<uint32_t>(waited) : UINT32_MAX;
                    if (waited >= timeout_us || relaxed_us >= timeout_us) return false;
                    hw_.relax();
                    relaxed_us += Hw::kRelaxUs;
                    continue;
                }
            }

            if (prepare_slot_locked(s, space, job)) {
                set_slot_busy_locked(s, true);
                slots_[s].aborted = false;
                slots_[s].priority = space.priority;
                slots_[s].last_used_seq = ++seq_;
                hw_.submit(s, space, job);
                hw_.unlock_sched();
                out_slot = s;
                return true;
            }

            /* Hardware operation on slot s failed: escalate to Level-2 full GPU reset (at most once). */
            const bool recovered = (reset_retries++ == 0u) && recover_gpu_locked();
            hw_.unlock_sched();
            if (!recovered) return false;
        }
    }

    bool prepare_slot_locked(uint32_t s, const Space &space, const JobPayload &job) noexcept {
        auto &sl = slots_[s];
        if (sl.owner != space.owner || sl.root_pa != space.root_pa) {
            if (sl.owner != 0u || sl.started) {
                /* Preserve CS0 state (HEAP_SET + TILER_OOM handler) when evicting a healthy idle client. */
                if (!evict_idle_slot_locked(s)) return false;
            }
            if (!load_slot_locked(s, space)) return false;
        } else {
            const bool prev_flush_err = __atomic_exchange_n(&sl.flush_failed, false, __ATOMIC_ACQ_REL);
            const bool dirty = __atomic_exchange_n(&sl.tables_changed, false, __ATOMIC_ACQ_REL);
            if (prev_flush_err) return false;
            if (dirty) {
                hw_.lock_space();
                const bool flushed = hw_.flush_space(s);
                hw_.unlock_space();
                if (!flushed) {
                    (void)contain_slot_locked(s, false);
                    return false;
                }
            }
        }

        if (!sl.started) {
            sl.started = hw_.start_group(s, space);
        } else if (!hw_.ring_has_room(s, job)) {
            if (!hw_.stop_group(s)) {
                sl.started = false;
                (void)unload_slot_locked(s);
                return false;
            }
            sl.started = hw_.start_group(s, space);
        }

        if (!sl.started) {
            (void)contain_slot_locked(s, false);
            return false;
        }
        return true;
    }

    bool load_slot_locked(uint32_t s, const Space &space) noexcept {
        auto &sl = slots_[s];
        __atomic_store_n(&sl.tables_changed, false, __ATOMIC_RELEASE);
        __atomic_store_n(&sl.flush_failed, false, __ATOMIC_RELEASE);
        hw_.lock_space();
        sl.owner = space.owner; /* load failure may already have taken effect in HW */
        sl.root_pa = space.root_pa;
        const bool ok = hw_.load_space(s, space.root_pa);
        hw_.unlock_space();
        if (!ok) {
            (void)contain_slot_locked(s, false);
        }
        return ok;
    }

    bool unload_slot_locked(uint32_t s) noexcept {
        auto &sl = slots_[s];
        hw_.lock_space();
        bool ok = true;
        if (sl.owner != 0u) {
            if (hw_.unload_space(s)) {
                sl.owner = 0u;
                sl.root_pa = 0ULL;
                sl.priority = 0u;
                sl.tables_changed = false;
                sl.flush_failed = false;
            } else {
                ok = false;
            }
        }
        hw_.unlock_space();
        return ok;
    }

    /* Evict a healthy idle client from slot s using CSG SUSPEND so its CS0 registers/heap/handlers
     * survive slot turnover across >7 concurrent clients. Falls back to terminate if suspend fails. */
    bool evict_idle_slot_locked(uint32_t s) noexcept {
        bool ok = true;
        if (slots_[s].started) {
            slots_[s].started = false;
            const uintptr_t old_owner = slots_[s].owner;
            if (!hw_.suspend_group(s, old_owner)) {
                hw_.drop_suspended(old_owner);
                ok = hw_.stop_group(s);
            }
        }
        ok = unload_slot_locked(s) && ok;
        return ok;
    }

    /* Level-1 containment on slot s only. After a page fault, unload AS first so stalled transactions
     * unblock and the CSG can terminate cleanly (matches Panthor MMU fault ordering). */
    bool contain_slot_locked(uint32_t s, bool page_fault) noexcept {
        const uintptr_t old_owner = slots_[s].owner;
        if (old_owner != 0u) hw_.drop_suspended(old_owner);
        bool ok = true;
        if (page_fault) ok = unload_slot_locked(s) && ok;
        if (slots_[s].started) {
            slots_[s].started = false;
            ok = hw_.stop_group(s) && ok;
        }
        ok = unload_slot_locked(s) && ok;
        return ok;
    }

    JobResult finish_fault_or_timeout(uint32_t slot, JobState state, uint32_t elapsed_us) noexcept {
        hw_.report(slot, state, elapsed_us);
        hw_.lock_sched();
        if (slots_[slot].aborted) {
            set_slot_busy_locked(slot, false);
            slots_[slot].aborted = false;
            wake_busy_slots_locked(slot);
            hw_.unlock_sched();
            return JobResult::Reset;
        }
        const bool contained = contain_slot_locked(slot, state == JobState::PageFault);
        set_slot_busy_locked(slot, false);
        if (!contained) {
            (void)recover_gpu_locked();
        } else {
            wake_busy_slots_locked(slot);
        }
        hw_.unlock_sched();
        return state == JobState::Running ? JobResult::TimedOut : JobResult::Faulted;
    }

    /* Level-2 recovery: drain all concurrent slot waiters, execute full GPU reset + FW reload.
     * Caller holds sched_lock and must NOT have its own slot marked busy. */
    bool recover_gpu_locked() noexcept {
        if (lost()) return false;
        __atomic_store_n(&reset_pending_, true, __ATOMIC_RELEASE);
        for (uint32_t i = 0u; i < num_slots_; ++i) {
            if (slots_[i].busy) {
                __atomic_store_n(&slots_[i].aborted, true, __ATOMIC_RELEASE);
                hw_.wake_slot(i);
            }
        }

        /* Wait (bounded) for all sibling polling threads to exit. */
        constexpr uint64_t kDrainLimitUs = 500000ULL;
        bool all_idle = false;
        for (uint64_t waited = 0u; waited <= kDrainLimitUs; waited += Hw::kRelaxUs) {
            all_idle = true;
            for (uint32_t i = 0u; i < num_slots_; ++i) {
                if (slots_[i].busy) {
                    all_idle = false;
                    break;
                }
            }
            if (all_idle) break;
            hw_.unlock_sched();
            hw_.relax();
            hw_.lock_sched();
        }

        if (!all_idle) {
            lose();
            __atomic_store_n(&reset_pending_, false, __ATOMIC_RELEASE);
            return false;
        }

        const bool reset_ok = hw_.reset_gpu();
        if (reset_ok) {
            hw_.lock_space();
            for (uint32_t i = 0u; i < num_slots_; ++i) {
                slots_[i] = {};
            }
            __atomic_store_n(&busy_mask_, 0u, __ATOMIC_RELEASE);
            hw_.unlock_space();
            __atomic_add_fetch(&reset_count_, 1ULL, __ATOMIC_RELAXED);
        } else {
            lose();
        }
        __atomic_store_n(&reset_pending_, false, __ATOMIC_RELEASE);
        return reset_ok;
    }

    Hw hw_{};
    Slot slots_[kMaxSlots]{};
    uint32_t num_slots_ = kMaxSlots;
    uint32_t busy_mask_ = 0u; /* bit s set iff slots_[s].busy (written under sched_lock, atomic rel/acq) */
    /* Bit 0: a slot is busy. Above it the total, less the time the busy stretch began, so that a reader
     * needs one load for a consistent pair. Written under sched_lock. */
    uint64_t busy_clock_ = 0ULL;
    uint64_t seq_ = 0ULL;
    uint64_t reset_count_ = 0ULL;
    bool reset_pending_ = false;
    bool lost_ = false;
};

} // namespace malum::rk3588_mali
