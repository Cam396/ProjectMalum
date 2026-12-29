// SPDX-License-Identifier: MIT
#pragma once
/* Pure cross-process IOSurface GPU-write tracker for RK3588 Mali-G610.
 *
 * Shared between rk3588_mali_sync.cpp (kernel) and C++20 host unit tests.
 * Tracks which IOSurface IDs currently have in-flight Mali GPU writes so
 * WindowServer (or another consumer) can wait with a bounded deadline before
 * compositing them, and automatically drops all marks when the writer closes.
 * Caller serializes all methods under its lock.
 */

#include "rk3588_mali_uapi.h"
#include <stdint.h>

namespace malum::rk3588_mali {

/* One privileged desktop group. The head remains in the ring until the scheduler returns.
 * A failure cancels the entire unissued suffix. A new session cannot inherit an old fence. */
struct StreamRing {
    static constexpr unsigned capacity = 128;
    struct Entry {
        MalumMaliStreamSubmit stream;
        bool tracked;
        uint64_t resets;
        uint64_t flip; /* a ticket: no stream, but the flip to its picture */
        uint32_t sid;
    };
    Entry entries[capacity]{};
    // Indexed by retired fence, independent of subsequent submissions to that slot.
    uint64_t accepted[capacity]{};
    bool flipped(uint64_t fence) const noexcept {
        return fence && fence <= completed && accepted[(fence - 1) % capacity] == fence;
    }
    uintptr_t owner = 0;
    uint64_t session = 0, submitted = 0, completed = 0, lost = 0;
    bool closing = false;

    bool open(uintptr_t client) noexcept {
        if (!client || owner || session == UINT64_MAX) return false;
        owner = client;
        ++session;
        submitted = completed = lost = 0;
        closing = false;
        return true;
    }
    bool owns(uintptr_t client, uint64_t id) const noexcept {
        return client && owner == client && session == id;
    }
    bool busy(uintptr_t client) const noexcept { return client && owner == client && submitted != completed; }
    bool room() const noexcept {
        return owner && !closing && !lost && submitted != UINT64_MAX && submitted - completed < capacity;
    }
    uint64_t push(Entry e) noexcept {
        if (!room()) return 0;
        entries[submitted % capacity] = e;
        return ++submitted;
    }
    const Entry &front() const noexcept { return entries[completed % capacity]; }
    void retire(bool success, bool flipped_ok = false) noexcept {
        if (completed == submitted) return;
        accepted[completed % capacity] = success && front().flip && flipped_ok ? completed + 1 : 0;
        ++completed;
        if (!success && !lost) lost = completed;
        if (closing && completed == submitted) owner = 0;
    }
    void stop() noexcept {
        closing = true;
        if (completed == submitted) owner = 0;
    }
};

class SurfaceWriteTracker {
  public:
    static constexpr uint32_t kMaxEntries = 64u;
    static constexpr uint32_t kMaxPerOwner = 16u;

    constexpr SurfaceWriteTracker() noexcept = default;

    bool begin(uintptr_t owner, uint32_t surface_id) noexcept {
        if (!owner || !surface_id) return false;
        Entry *free_slot = nullptr;
        uint32_t owned = 0u;
        for (Entry &e : entries_) {
            if (e.count == 0u) {
                if (!free_slot) free_slot = &e;
                continue;
            }
            if (e.owner != owner) continue;
            if (e.surface_id == surface_id) {
                if (e.count == UINT32_MAX) return false;
                ++e.count;
                return true;
            }
            ++owned;
        }
        if (!free_slot || owned >= kMaxPerOwner) return false;
        *free_slot = {owner, surface_id, 1u};
        return true;
    }

    bool end(uintptr_t owner, uint32_t surface_id) noexcept {
        if (!owner || !surface_id) return false;
        for (Entry &e : entries_) {
            if (e.count != 0u && e.owner == owner && e.surface_id == surface_id) {
                if (--e.count == 0u) e = {};
                return true;
            }
        }
        return false;
    }

    bool any_busy(const uint32_t *surface_ids, uint32_t count) const noexcept {
        if (!surface_ids || count == 0u) return false;
        for (const Entry &e : entries_) {
            if (e.count == 0u) continue;
            for (uint32_t i = 0u; i < count; ++i) {
                if (surface_ids[i] != 0u && e.surface_id == surface_ids[i]) return true;
            }
        }
        return false;
    }

    uint32_t drop_owner(uintptr_t owner) noexcept {
        if (!owner) return 0u;
        uint32_t dropped = 0u;
        for (Entry &e : entries_) {
            if (e.count != 0u && e.owner == owner) {
                e = {};
                ++dropped;
            }
        }
        return dropped;
    }

    uint32_t active_count() const noexcept {
        uint32_t n = 0u;
        for (const Entry &e : entries_) {
            if (e.count != 0u) ++n;
        }
        return n;
    }

  private:
    struct Entry {
        uintptr_t owner = 0u;
        uint32_t surface_id = 0u;
        uint32_t count = 0u;
    };

    Entry entries_[kMaxEntries]{};
};

} // namespace malum::rk3588_mali
