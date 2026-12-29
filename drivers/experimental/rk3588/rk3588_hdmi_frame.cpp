/* SPDX-License-Identifier: MIT */
/* IOMFB frame info for the Mali plane path, using the 26B131 tag ABI in display_frame_info.hpp. */
#include "display_frame_info.hpp"
#include "display_hotplug.hpp"
#include "rk3588_scanout.hpp"
#include "rk3588_graphics_kpi.hpp"

namespace malum::rk3588_hdmi {
namespace hotplug = malum::display::hotplug;
namespace info = malum::display::frameinfo;
static IOLock *g_notify_lock;
static hotplug::NotifyTable<void> g_notify{};
static FrameNotices notices{};
static NewestSwap newest{};
static uint64_t lifetime;

bool init_notifications() noexcept {
    kpi_nanoseconds_to_absolutetime(250000000ULL, &lifetime);
    g_notify_lock = kpi_IOLockAlloc();
    return g_notify_lock != nullptr;
}

void notify_forget(void *uc) noexcept {
    if (!g_notify_lock) return;
    void *drop[hotplug::kNotifyTypes]{};
    uint32_t n = 0u;
    kpi_IOLockLock(g_notify_lock);
    notices.forget(uc);
    newest.forget(uc);
    g_notify.remove(uc, [&](void *p) {
        if (n < hotplug::kNotifyTypes) drop[n++] = p;
    });
    kpi_IOLockUnlock(g_notify_lock);
    for (uint32_t i = 0u; i < n; ++i)
        kpi_ipc_port_release_send(drop[i]);
}

IOReturn register_port(void *self, void *port, uint32_t type, bool closed) noexcept {
    if (!g_notify_lock) return kIOReturnNotReady;
    void *old = nullptr;
    kpi_IOLockLock(g_notify_lock);
    if (type == hotplug::kNotifyFrameInfo) notices.forget(self);
    const IOReturn rc = g_notify.register_port_if_open(closed, self, type, port, [&](void *p) { old = p; });
    kpi_IOLockUnlock(g_notify_lock);
    if (old) kpi_ipc_port_release_send(old);
    return rc;
}

IOReturn frame_method(void *self, task_t task, uint32_t selector, IOExternalMethodArguments *a) noexcept {
    if (!a) return kIOReturnBadArgument;
    if (selector < 72 || selector > 74) return kIOReturnUnsupported;
    if (selector == 74) {
        const uint64_t tag = a->scalarInput && a->scalarInputCount ? a->scalarInput[0] : 0;
        if (tag >= info::kTags) return kIOReturnBadArgument;
        if (a->structureOutput && a->structureOutputSize) {
            if (a->structureOutputSize < sizeof(info::kTagNames[0])) return kIOReturnBadArgument;
            mem_zero(a->structureOutput, a->structureOutputSize);
            mem_copy(a->structureOutput, info::kTagNames[tag], sizeof(info::kTagNames[0]));
        }
        if (a->scalarOutput && a->scalarOutputCount >= 2) {
            a->scalarOutput[0] = info::kTags;
            a->scalarOutput[1] = 0;
            a->scalarOutputCount = 2;
        }
        return kIOReturnSuccess;
    }
    if (!g_notify_lock) return kIOReturnNotReady;
    if (!a->scalarInput || a->scalarInputCount < (selector == 72 ? 3u : 2u)) return kIOReturnBadArgument;
    const auto *in = a->scalarInput;
    IOReturn rc = kIOReturnSuccess;
    kpi_IOLockLock(g_notify_lock);
    if (selector == 72) {
        if (in[2] == hotplug::kNotifyFrameInfo) notices.forget(self);
        if (in[2] >= hotplug::kNotifyTypes)
            rc = kIOReturnBadArgument;
        else
            rc = g_notify.set_notify(self, in[0], in[1], static_cast<uint32_t>(in[2]),
                                     [&](void *port, uint64_t cb, uint64_t rf, uint64_t ref[8]) {
                                         kpi_IOUserClient_setAsyncReference64(ref, port, cb, rf, task);
                                     });
    } else if (in[0] == hotplug::kNotifyFrameInfo) {
        if (in[1] >= (1u << info::kTags))
            rc = kIOReturnBadArgument;
        else if (!g_notify.set_tags(self, static_cast<uint32_t>(in[1])))
            rc = kIOReturnNotReady;
    } else
        rc = kIOReturnUnsupported;
    kpi_IOLockUnlock(g_notify_lock);
    return rc;
}

// CanDrop is nonblocking. The registration lock pins the port through the send.
static void deliver(const SwapNotice &n, uint64_t ticks) noexcept {
    auto *to = g_notify.find(n.client);
    if (!to || !to->info.armed) return;
    auto &i = to->info;
    if (ticks <= i.last) {
        return;
    }
    uint64_t args[info::kMaxArgs];
    const unsigned count = info::message(args, i.tags, n.id, ticks, i.last, n.requested);
    if (kpi_IOUserClient_sendAsyncResult64WithOptions(i.ref, kIOReturnSuccess, args, count, 1u) ==
        kIOReturnSuccess) {
        i.last = ticks;
    }
}

// The IOMFB caller must validate the 26B131 swap record size (0x6e0 bytes).
void note_swap(void *client, const uint32_t *in, uint64_t entered) noexcept {
    const uint32_t sid = in[0x9c / 4];
    if (!sid || !g_notify.info_wanted(0)) return;
    if (kpi_kauth_getuid() != 88u && kpi_kauth_getuid() != 0u) return;
    kpi_IOLockLock(g_notify_lock);
    auto *to = g_notify.find(client);
    if (to && to->info.armed && !to->info.display) {
        notices.submit({sid, in[0x98 / 4], in[0] | uint64_t(in[1]) << 32, entered, client}, lifetime);
    }
    kpi_IOLockUnlock(g_notify_lock);
}

void publish_swap(const void *client, uint32_t sid) noexcept {
    kpi_IOLockLock(g_notify_lock);
    newest.submit(sid, client);
    kpi_IOLockWakeup(g_notify_lock, &newest, false);
    kpi_IOLockUnlock(g_notify_lock);
}

void end_swap_waits() noexcept {
    if (!g_notify_lock) return;
    kpi_IOLockLock(g_notify_lock);
    kpi_IOLockWakeup(g_notify_lock, &newest, false);
    kpi_IOLockUnlock(g_notify_lock);
}

IOReturn wait_swap(const bool *closing, uint64_t seen, uint32_t timeout_us, uint64_t &sid,
                   uint64_t &sequence) noexcept {
    if (!g_notify_lock) return kIOReturnNotReady;
    uint64_t delta = 0;
    kpi_nanoseconds_to_absolutetime(timeout_us * 1000ULL, &delta);
    const uint64_t deadline = kpi_mach_absolute_time() + delta;
    bool over = !timeout_us;
    IOReturn rc = kIOReturnSuccess;
    kpi_IOLockLock(g_notify_lock);
    for (;;) {
        if (__atomic_load_n(closing, __ATOMIC_ACQUIRE))
            rc = kIOReturnAborted;
        else if (newest.after(seen)) {
            sid = newest.surface;
            sequence = newest.sequence;
        } else if (over)
            rc = kIOReturnTimeout;
        else {
            // A process that ends must not wait for the deadline. Any other interruption just asks again.
            over = kpi_IOLockSleepDeadline(g_notify_lock, &newest, deadline, kThreadAbortsafe) != 0;
            continue;
        }
        break;
    }
    kpi_IOLockUnlock(g_notify_lock);
    return rc;
}

void picture_shown(uint32_t sid, uint64_t ticks) noexcept {
    if (!g_notify_lock || !g_notify.info_wanted(0)) return;
    kpi_IOLockLock(g_notify_lock);
    notices.shown(sid, ticks, lifetime, deliver);
    kpi_IOLockUnlock(g_notify_lock);
}
} // namespace malum::rk3588_hdmi
