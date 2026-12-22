// SPDX-License-Identifier: MIT
#pragma once
/* NVMe I/O commands in flight at once: which slot each command occupies, and matching completions to
 * slots. No kernel dependencies, so the bookkeeping is host-tested (tests/nvme_io_slots_driver.cpp).
 *
 * The caller serializes every call but done() with one lock. A slot is Free, Owned (taken; its PRP list
 * is being written, outside the lock) or Issued (in the SQ). A command's ID is its slot in the low six
 * bits and a sequence number above, so a stale or stray completion is recognized and not credited to
 * the slot's next command. NVMe 2.0 base specification: the CQE phase tag (status bit 0) flips on each
 * pass through the queue; an SQ of N entries holds N - 1 commands.
 */

#include <stdint.h>

namespace malum::nvme::slots {

inline constexpr uint32_t kFree = 0u, kOwned = 1u, kIssued = 2u;
inline constexpr uint16_t kAborted = 0xFFFFu; /* status of a command ended by a controller reset */

struct Slot {
    uint32_t state;
    uint32_t done; /* set with release order once status is final; read with acquire order */
    uint16_t cid;
    uint16_t status; /* CQE status without the phase bit */
};

template <uint32_t N> struct Table {
    static_assert(N >= 1u && N <= 64u, "the slot number lives in the CID's low six bits");
    Slot slots[N];
    uint16_t seq;

    /* A free slot, now Owned, or -1. */
    int try_acquire() noexcept {
        for (uint32_t i = 0; i < N; ++i) {
            if (slots[i].state == kFree) {
                slots[i].state = kOwned;
                __atomic_store_n(&slots[i].done, 0u, __ATOMIC_RELAXED);
                return static_cast<int>(i);
            }
        }
        return -1;
    }

    /* Marks Owned slot i Issued and returns the CID to put in its SQE. Also used to issue a retry. */
    uint16_t issue(int i) noexcept {
        Slot &s = slots[i];
        seq = static_cast<uint16_t>(seq + 1u);
        s.cid = static_cast<uint16_t>(((seq & 0x3FFu) << 6) | static_cast<uint32_t>(i));
        s.status = 0u;
        __atomic_store_n(&s.done, 0u, __ATOMIC_RELAXED);
        s.state = kIssued;
        return s.cid;
    }

    /* Credits one CQE. False for a CQE that matches no command in flight. */
    bool complete(uint16_t cid, uint16_t status) noexcept {
        const uint32_t i = cid & 0x3Fu;
        if (i >= N) return false;
        Slot &s = slots[i];
        if (s.state != kIssued || s.cid != cid || __atomic_load_n(&s.done, __ATOMIC_ACQUIRE)) return false;
        s.status = status;
        __atomic_store_n(&s.done, 1u, __ATOMIC_RELEASE);
        return true;
    }

    /* After a controller reset: no command in flight will complete. */
    void fail_issued() noexcept {
        for (auto &s : slots) {
            if (s.state == kIssued && !__atomic_load_n(&s.done, __ATOMIC_ACQUIRE)) {
                s.status = kAborted;
                __atomic_store_n(&s.done, 1u, __ATOMIC_RELEASE);
            }
        }
    }

    void release(int i) noexcept { slots[i].state = kFree; }

    /* May be called without the lock. */
    bool done(int i) const noexcept { return __atomic_load_n(&slots[i].done, __ATOMIC_ACQUIRE) != 0u; }

    uint32_t in_flight() const noexcept {
        uint32_t n = 0;
        for (const auto &s : slots)
            n += (s.state == kIssued && !__atomic_load_n(&s.done, __ATOMIC_ACQUIRE));
        return n;
    }
};

/* Consumes every posted CQE from cq (depth entries), crediting each to t. Cqe needs cid and status
 * members; barrier() runs before each phase check, and after it so that the command id is not read
 * before the controller wrote it. Returns the number consumed (the caller rings the CQ head doorbell if
 * non-zero) and counts strays. */
template <typename Cqe, typename TableT, typename Barrier>
uint32_t reap(volatile Cqe *cq, uint32_t depth, uint16_t &head, uint8_t &phase, TableT &t, uint32_t &strays,
              Barrier &&barrier) noexcept {
    uint32_t n = 0;
    for (;;) {
        barrier();
        const uint16_t status = cq[head].status;
        if ((status & 1u) != phase) break;
        barrier();
        if (!t.complete(cq[head].cid, static_cast<uint16_t>(status >> 1))) ++strays;
        if (++head >= depth) {
            head = 0u;
            phase ^= 1u;
        }
        ++n;
    }
    return n;
}

} // namespace malum::nvme::slots
