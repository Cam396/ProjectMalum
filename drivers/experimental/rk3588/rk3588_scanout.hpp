// SPDX-License-Identifier: MIT
#pragma once
#include <stdint.h>
#include "rk3588_mali_uapi.h"

namespace malum::rk3588_hdmi {

inline constexpr uintptr_t kCompositor = 1u; // kernel-only, never a user client address

struct SwapNotice {
    uint32_t surface, id;
    uint64_t requested, accepted;
    const void *client;

    bool matches(uint32_t sid, uint64_t observed, uint64_t lifetime) const noexcept {
        return surface && sid == surface && observed >= accepted && observed - accepted <= lifetime;
    }
};

// Only the dedicated cursor plane can change without a desktop back buffer.
constexpr bool independent_cursor(bool hardware, uint32_t updates, uint32_t cursor_mask) noexcept {
    return hardware && updates == cursor_mask;
}

constexpr bool primary_swap(uint32_t updates, uint32_t disabled) noexcept {
    return (updates & ~disabled & 1u) != 0;
}

/* The surface that IOMobileFramebuffer was last asked to show, for the plug-in, which draws it into a plane. Only the
 * newest swap counts: one that comes before the plug-in has asked replaces the one before. */
struct NewestSwap {
    uint32_t surface = 0;
    uint64_t sequence = 0;
    const void *client = nullptr;

    void submit(uint32_t sid, const void *from) noexcept {
        surface = sid;
        client = from;
        ++sequence;
    }
    // The next WindowServer must not get the last one's surface.
    void forget(const void *from) noexcept {
        if (client != from) return;
        surface = 0;
        client = nullptr;
    }
    bool after(uint64_t seen) const noexcept { return surface && sequence != seen; }
};

// The plane ABI carries a surface ID but no swap sequence. Retain only the latest swap per SID and client. A flip
// follows the swap that it shows, so a flip without a waiting swap has nobody to tell.
struct FrameNotices {
    SwapNotice waiting[16];
    uint64_t superseded, expired, overflow, unmatched;

    void forget(const void *client) noexcept {
        for (auto &n : waiting)
            if (n.client == client) n = {};
    }

    void expire(uint64_t now, uint64_t age) noexcept {
        for (auto &n : waiting) {
            if (n.surface && now >= n.accepted && now - n.accepted > age) {
                n = {};
                ++expired;
            }
        }
    }

    void submit(SwapNotice swap, uint64_t age) noexcept {
        expire(swap.accepted, age);
        auto *slot = waiting;
        for (auto &n : waiting) {
            if (n.client == swap.client && n.surface == swap.surface) {
                ++superseded;
                n = swap;
                return;
            }
            if (n.accepted < slot->accepted) slot = &n;
        }
        if (slot->surface) ++overflow;
        *slot = swap;
    }

    template <class Send> void shown(uint32_t sid, uint64_t ticks, uint64_t age, Send send) noexcept {
        expire(ticks, age);
        bool found = false;
        for (auto &n : waiting) {
            if (!n.matches(sid, ticks, age)) continue;
            send(n, ticks);
            n = {};
            found = true;
        }
        if (!found) ++unmatched;
    }
};

/* Serialized by the display lock. A submitted flip belongs to VP0, even after client close.
 * A client may only cancel its own drawing. An undrained GPU keeps the reservation. */
struct Scanout {
    bool dual = false;
    bool pending = false;
    bool standby = false, stalled = false;
    uint32_t front = 0;
    uintptr_t owner = 0;
    uint64_t ticket = 0;
    uint32_t jobs = 0;
    uint64_t shown = 0; // flips that a frame start has picked up
    bool completed = false, failed = false, cancelled = false;
    bool sealed = false; // its flip is queued: later streams belong to the next picture

    void observe(bool frame_start) noexcept {
        if (pending && frame_start) {
            front ^= 1u;
            pending = false;
            stalled = false;
            ++shown;
        }
    }

    void set_standby(bool off) noexcept {
        if (standby && !off) stalled = false;
        standby = off;
    }

    bool wait_for_frame(uint64_t elapsed_us, unsigned sleeps) noexcept {
        if (!pending || standby || stalled) return false;
        // Clearing FS after CFG_DONE can discard one edge. Allow two 60 Hz periods
        // plus scheduler jitter. Without FS, later callers only sample until recovery.
        if (elapsed_us < 40000 && sleeps < 40) return true;
        stalled = true;
        return false;
    }

    bool acquire(uintptr_t client) noexcept {
        if (!dual || !client || pending || owner) return false;
        owner = client;
        if (!++ticket) ++ticket;
        completed = failed = cancelled = sealed = false;
        return true;
    }

    bool owns(uintptr_t client, uint64_t id) const noexcept {
        return client && owner == client && ticket == id && !cancelled;
    }

    bool start(uintptr_t client) noexcept {
        if (!client || owner != client || cancelled || sealed || jobs == UINT32_MAX) return false;
        ++jobs;
        return true;
    }

    bool seal(uintptr_t client, uint64_t id) noexcept {
        if (!owns(client, id) || sealed) return false;
        sealed = true;
        return true;
    }

    void done(uintptr_t client, bool ok) noexcept {
        if (!client || client != owner || !jobs) return;
        failed |= !ok;
        completed |= ok;
        if (!--jobs && cancelled) owner = 0;
    }

    void close(uintptr_t client) noexcept {
        if (client && client == owner) {
            cancelled = true;
            if (!jobs) owner = 0;
        }
    }

    bool finish(uintptr_t client, uint64_t id, uint32_t action, bool queued = false) noexcept {
        if (!owns(client, id)) return false;
        if (action == MALUM_MALI_CANCEL) {
            close(client);
            return true;
        }
        if (sealed != queued || jobs || failed) return false;
        if (action != MALUM_MALI_GPU_DONE && action != MALUM_MALI_CPU_DONE) return false;
        // All owner streams are counted, including work unrelated to a CPU frame.
        if (action == MALUM_MALI_GPU_DONE && !completed) return false;
        owner = 0;
        pending = true;
        return true;
    }
};

} // namespace malum::rk3588_hdmi
