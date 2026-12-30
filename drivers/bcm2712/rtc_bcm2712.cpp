// SPDX-License-Identifier: MIT
/*
 * Project Malum — Raspberry Pi 5 DA9091 PMIC Hardware RTC Driver (IORTC)
 *
 * Bridges XNU's native IORTC subsystem (`AppleVirtualPlatformARMPE` -> `PEGetGMTTimeOfDay` /
 * `PESetGMTTimeOfDay`) to the Raspberry Pi 5 DA9091 PMIC RTC exposed via VideoCore Property
 * Mailbox tags `0x00030087` (GET_RTC_REG) and `0x00038087` (SET_RTC_REG).
 *
 * Scheduled power-on via IOPMrootDomain PMSettingController and DA9091 alarm ported from
 * Pectin b508a96be (github.com/Cosmo/pectin, MIT, Copyright (c) 2026 pectin contributors).
 */

#include "rtc_bcm2712.hpp"
#include "clock_sleep_policy.hpp"
#include "rtc_policy.hpp"
#include "sleep_pi5.hpp"
#include "vc_mailbox.hpp"
#include "vma2_kpi.hpp"

namespace malum::rtc {

#if !defined(__aarch64__)
uint64_t host_test_cntpct() noexcept;
uint64_t host_test_cntfrq() noexcept;
#endif

namespace {

inline constexpr uint32_t kRtcInstanceSize = 0x200u;
/* kIOServiceRequired: terminate even if the virtual RTC is held open. Asynchronous on purpose: a
 * synchronous terminate could block early boot until every client of the old RTC closes it. */
inline constexpr IOOptionBits kTerminateRequired = 0x1u;

CustomMetaClass g_rtc_meta{};
uint64_t *g_rtc_vptr = nullptr;
IOService *g_rtc_svc = nullptr;
IOService *g_retired_rtcs[8] = {};
uint32_t g_retired_rtc_count = 0u;
bool g_ready = false;
bool g_logged_read = false;

/* Battery-less boards: the DA9091 counts from power-on and holds no date, so RTC_TIME reads 1970
 * plus uptime (seen on a Pi 5 without the RTC cell by the DarwinTV bench under Linux rpi-rtc).
 * Publishing that would start macOS in 1970: certificate checks fail until timed fixes the clock.
 * Below this floor (2026-12-01 00:00 UTC, before any Malum build) we report the floor instead, so
 * the calendar starts close and timed/NTP corrects it; RTCPlausible=0 in the registry says which.
 * An RTC years ahead (kCeilingEpoch) is treated the same way. */
/* Voltage is a boot snapshot. A later calendar correction can change plausibility. */
uint32_t g_bbat_uv = 0, g_min_uv = 0;
bool g_bbat_ok = false;
AlarmEnableProp g_alarm_prop{};
WriteLimiter g_write_limiter{};
JumpGuard g_jump_guard{};
uint64_t g_writes_skipped = 0u;

Battery publish_epoch(IOService *svc, uint32_t epoch) noexcept {
    const bool plausible = epoch_plausible(epoch);
    /* Only a date before the floor hints at a lost supply; one too far ahead was set. */
    const Battery battery = battery_state(epoch >= kFloorEpoch, g_bbat_uv, g_min_uv, g_bbat_ok);
    kpi_IORegistryEntry_setPropU64(svc, "RTCEpochSeconds", epoch, 64u);
    kpi_IORegistryEntry_setPropU64(svc, "RTCPlausible", plausible, 32u);
    kpi_IORegistryEntry_setPropU64(svc, "RTCBatteryLowValid", battery != Battery::Unknown, 32u);
    if (battery != Battery::Unknown)
        kpi_IORegistryEntry_setPropU64(svc, "RTCBatteryLow", battery == Battery::Low, 32u);
    return battery;
}

/* Linux drivers/rtc/rtc-rpi.c clears pending by writing 1. Preserve the
 * wake evidence separately from the post-clear reading. Only called at init. */
void clear_pending(IOService *svc) noexcept {
    uint32_t pending;
    if (!mbox::get_rtc_reg(mbox::kRtcRegAlarmPending, &pending)) {
        klog("[PI5-RTC] alarm pending unreadable, skipping clear\n");
        return;
    }
    kpi_IORegistryEntry_setPropU64(svc, "RTCAlarmPendingAtBoot", pending, 32u);
    const bool ok = mbox::set_rtc_reg(mbox::kRtcRegAlarmPending, 1u);
    uint32_t after;
    if (!mbox::get_rtc_reg(mbox::kRtcRegAlarmPending, &after)) {
        klog("[PI5-RTC] alarm pending=%u clear=%s readback failed\n", pending, ok ? "sent" : "failed");
        return;
    }
    kpi_IORegistryEntry_setPropU64(svc, "RTCAlarmPending", after, 32u);
    klog("[PI5-RTC] alarm pending=%u clear=%s readback=%u\n", pending, ok && !after ? "ok" : "failed", after);
}

const OSMetaClass *rtc_getMetaClass(const void *) noexcept {
    return g_rtc_meta.as_meta();
}
OSObject *rtc_alloc(const OSMetaClass *) noexcept {
    return nullptr;
}
void rtc_dtor_noop(void *) noexcept {}

long rtc_getGMTTimeOfDay(void *) noexcept {
    uint32_t epoch = 0u;
    if (!read_epoch(epoch)) return 0L;
    return static_cast<long>(epoch);
}

uint64_t read_cntpct() noexcept {
#if defined(__aarch64__)
    uint64_t v = 0u;
    __asm__ volatile("isb\nmrs %0, cntpct_el0" : "=r"(v));
    return v;
#else
    return host_test_cntpct();
#endif
}

uint64_t read_cntfrq() noexcept {
#if defined(__aarch64__)
    uint64_t v = 0u;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
    return v;
#else
    return host_test_cntfrq();
#endif
}

/* Continuous time from CNTPCT: uptime pauses during sleep, which would trip JumpGuard after 30 days. */
uint64_t continuous_usec() noexcept {
    const uint64_t freq = read_cntfrq();
    return freq ? clock_policy::ticks_to_usecs(read_cntpct(), freq) : now_usec();
}

/* Skipped writes are counted in RTCWritesSkipped, not logged: they come in bursts. */
bool skip_write(uint32_t epoch, uint64_t now_us) noexcept {
    if (g_write_limiter.should_write(epoch, now_us)) return false;
    ++g_writes_skipped;
    if (g_rtc_svc) kpi_IORegistryEntry_setPropU64(g_rtc_svc, "RTCWritesSkipped", g_writes_skipped, 64u);
    return true;
}

void store_time(const char *name, uint32_t epoch) noexcept {
    const uint64_t now = continuous_usec();
    if (!g_jump_guard.may_store(epoch, now)) {
        klog("[PI5-RTC] %s(%u) -> not stored, more than 30 days ahead of the RTC\n", name, epoch);
        return;
    }
    if (skip_write(epoch, now)) return;
    const bool ok = write_epoch(epoch);
    if (ok) g_write_limiter.record(epoch, now);
    klog("[PI5-RTC] %s(%u) -> %s\n", name, epoch, ok ? "OK" : "FAIL");
}

void rtc_setGMTTimeOfDay(void *, long secs) noexcept {
    if (secs < 0L || static_cast<uint64_t>(secs) > 0xFFFFFFFFULL) return;
    store_time("setGMTTimeOfDay", static_cast<uint32_t>(secs));
}

void rtc_getUTCTimeOfDay(void *, unsigned long *secs, unsigned int *microsecs) noexcept {
    uint32_t epoch = 0u;
    const bool ok = read_epoch(epoch);
    if (!ok) epoch = 0u;
    if (secs) *secs = static_cast<unsigned long>(epoch);
    if (microsecs) *microsecs = 0u;
    if (!g_logged_read) {
        g_logged_read = true;
        klog("[PI5-RTC] getUTCTimeOfDay() -> epoch=%u (%s)\n", epoch, ok ? "OK" : "FAIL");
    }
}

void rtc_setUTCTimeOfDay(void *, unsigned long secs, unsigned int) noexcept {
    if (static_cast<uint64_t>(secs) > 0xFFFFFFFFULL) return;
    store_time("setUTCTimeOfDay", static_cast<uint32_t>(secs));
}

/* Linux drivers/rtc/rtc-rpi.c: SET_RTC_REG {4, microvolts}, limits in 5 and 6.
 * Never retry a write. Publish only the effective setting read from firmware. */
bool configure_charge(uint32_t min_uv, uint32_t &actual_uv) noexcept {
    const auto request = charge_request(kpi_PE_boot_args());
    uint32_t target = 0;
    if (request.mode == Charge::Invalid) {
        klog("[PI5-RTC] invalid malum_rtc_charge, no write\n");
    } else if (request.mode != Charge::Absent) {
        uint32_t max_uv = 0;
        if (mbox::get_rtc_reg(mbox::kRtcRegBbatChgVoltsMax, &max_uv)) target = request.clamp(min_uv, max_uv);
        if (!target) klog("[PI5-RTC] invalid charge range %u..%u uV, no write\n", min_uv, max_uv);
    }

    const bool wrote = target && mbox::set_rtc_reg(mbox::kRtcRegBbatChgVolts, target);
    const bool read = mbox::get_rtc_reg(mbox::kRtcRegBbatChgVolts, &actual_uv);
    if (target) {
        klog("[PI5-RTC] charge set=%u uV write=%s readback=%u uV (%s)\n", target, wrote ? "ok" : "failed",
             actual_uv,
             !read                 ? "read failed"
             : actual_uv == target ? "match"
                                   : "mismatch");
    } else {
        klog("[PI5-RTC] charge unchanged (no write) readback=%u uV (%s)\n", actual_uv,
             read ? "ok" : "read failed");
    }
    return read;
}

void rtc_setAlarmEnable(void *, uint32_t enable) noexcept {
    const uint32_t next = enable ? 1u : 0u;
    const bool ok = mbox::set_rtc_reg(mbox::kRtcRegAlarmEnable, next);
    if (g_alarm_prop.wrote(ok, next) && g_rtc_svc)
        kpi_IORegistryEntry_setPropU64(g_rtc_svc, "RTCAlarmEnabled", g_alarm_prop.value, 32u);
    klog("[PI5-RTC] setAlarmEnable(%u) -> %s\n", next, ok ? "OK" : "FAIL");
}

// Retire any preexisting virtual IORTC instance (such as ApplePL031RTC matched
// from QEMU's vma2 ADT pl031-rtc node) so AppleVirtualPlatformARMPE resolves
// waitForService("IORTC") exclusively to the physical DA9091 PMIC RTC.
void retire_virtual_rtcs() noexcept {
    for (uint32_t i = 0u; i < 8u; ++i) {
        OSDictionary *match = kpi_IOService_serviceMatching("IORTC", nullptr);
        if (!match) break;
        IOService *existing = kpi_IOService_copyMatchingService(match);
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(match));
        if (!existing) break;
        if (existing == g_rtc_svc) {
            kpi_OSObject_release(reinterpret_cast<const OSObject *>(existing));
            break;
        }
        klog("[PI5-RTC] Retiring preexisting virtual IORTC %p\n", existing);
        const bool ok = kpi_IOService_terminate(existing, kTerminateRequired);
        // Intentionally retain the terminated virtual RTC (ApplePL031RTC does not
        // unregister its kern.monotonicclock_{secs,usecs} sysctls in stop(), so
        // freeing the object causes a UAF when clock_initialize_calendar or sysctl runs).
        if (g_retired_rtc_count < 8u) {
            g_retired_rtcs[g_retired_rtc_count++] = existing;
        } else {
            kpi_OSObject_release(reinterpret_cast<const OSObject *>(existing));
        }
        if (!ok) break;
    }
}

const OSSymbol *g_sym_power_cal = nullptr;
const OSSymbol *g_sym_wake_cal = nullptr;
const OSSymbol *g_sym_wake_rel = nullptr;
OSObject *g_pm_setting_handle = nullptr;
uint32_t g_power_on_epoch = 0u;
uint32_t g_wake_epoch = 0u;
uint32_t g_wake_relative_sec = 0u;

IOReturn pm_setting_changed(OSObject *, const OSSymbol *type, OSObject *value, uintptr_t) noexcept {
    if (!type || !value) return kIOReturnBadArgument;
    if (type == g_sym_power_cal || type == g_sym_wake_cal) {
        if (!kpi_OSMetaClassBase_metaCast(value, "OSData")) return kIOReturnBadArgument;
        if (kpi_OSData_getLength(value) < sizeof(CalendarDate)) return kIOReturnBadArgument;
        const void *bytes = kpi_OSData_getBytesNoCopy(value);
        if (!bytes) return kIOReturnBadArgument;
        CalendarDate date{};
        mem_copy(&date, bytes, sizeof(date));
        const uint32_t epoch = calendar_to_epoch(date);
        if (date.year != 0u && epoch == 0u) return kIOReturnBadArgument;
        if (type == g_sym_power_cal) {
            __atomic_store_n(&g_power_on_epoch, epoch, __ATOMIC_RELEASE);
            klog("[PI5-RTC] scheduled power-on: %s (epoch=%u)\n", epoch ? "set" : "cleared", epoch);
        } else {
            __atomic_store_n(&g_wake_epoch, epoch, __ATOMIC_RELEASE);
            klog("[PI5-RTC] scheduled wake: %s (epoch=%u)\n", epoch ? "set" : "cleared", epoch);
        }
        return kIOReturnSuccess;
    }
    if (type == g_sym_wake_rel) {
        if (!kpi_OSMetaClassBase_metaCast(value, "OSNumber")) return kIOReturnBadArgument;
        const uint64_t raw = kpi_OSNumber_unsigned64BitValue(value);
        if (raw > 0xFFFFFFFFULL) return kIOReturnBadArgument;
        const uint32_t secs = static_cast<uint32_t>(raw);
        __atomic_store_n(&g_wake_relative_sec, secs, __ATOMIC_RELEASE);
        klog("[PI5-RTC] scheduled relative wake: %u s\n", secs);
        return kIOReturnSuccess;
    }
    return kIOReturnUnsupported;
}

uint32_t g_armed_rel = 0u;
uint32_t g_armed_cal = 0u;
uint64_t g_armed_cal_ct = 0u; /* the counter value that g_armed_cal stands for */

/* A date that came while macOS was going to sleep still wakes it. An older one passed while it was awake. */
constexpr uint64_t kJustDueSeconds = 30u;

void sleep_will_sleep(sleep::Kind) noexcept {
    const uint32_t rel = __atomic_load_n(&g_wake_relative_sec, __ATOMIC_ACQUIRE);
    const uint32_t cal = __atomic_load_n(&g_wake_epoch, __ATOMIC_ACQUIRE);
    g_armed_rel = rel;
    g_armed_cal = (rel == 0u) ? cal : 0u;
    unsigned long now_sec = 0ul;
    uint32_t now_us = 0u;
    kpi_clock_get_calendar_microtime(&now_sec, &now_us);
    const uint64_t wait_secs = select_wake_seconds(rel, cal, static_cast<uint64_t>(now_sec));
    const uint64_t now_ct = read_cntpct();
    if (wait_secs == 0u) {
        if (cal != 0u && rel == 0u) {
            /* Used up either way, so later sleeps do not see it again. */
            uint32_t exp = cal;
            __atomic_compare_exchange_n(&g_wake_epoch, &exp, 0u, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
            g_armed_cal = 0u;
            const bool just_due = static_cast<uint64_t>(now_sec) - cal <= kJustDueSeconds;
            sleep::set_wake_time(!just_due ? 0ULL : now_ct ? now_ct : 1ULL);
            klog("[PI5-RTC] scheduled wake epoch=%u %s (now=%lu)\n", cal,
                 just_due ? "is due, waking at once" : "already passed, no wake timer", now_sec);
            return;
        }
        sleep::set_wake_time(0u);
        return;
    }
    const uint64_t freq = read_cntfrq();
    uint64_t target_ct = wake_counter(now_ct, freq, wait_secs);
    if (rel == 0u && target_ct != 0u && now_us < 1000000u && freq <= UINT64_MAX / 1000000ULL) {
        const uint64_t sub = (static_cast<uint64_t>(now_us) * freq) / 1000000ULL;
        if (target_ct > sub && target_ct - sub >= now_ct) target_ct -= sub;
    }
    g_armed_cal_ct = target_ct;
    sleep::set_wake_time(target_ct);
    if (target_ct != 0u) {
        klog("[PI5-RTC] armed sleep wake in %llu s (cntpct=0x%llx -> 0x%llx, frq=%llu Hz)\n",
             static_cast<unsigned long long>(wait_secs), static_cast<unsigned long long>(now_ct),
             static_cast<unsigned long long>(target_ct), static_cast<unsigned long long>(freq));
    } else {
        klog("[PI5-RTC] sleep wake not armed: invalid counter/frequency (wait=%llu s frq=%llu Hz)\n",
             static_cast<unsigned long long>(wait_secs), static_cast<unsigned long long>(freq));
    }
}

void sleep_did_wake(sleep::Kind, sleep::Reason reason) noexcept {
    if (reason == sleep::Reason::Never) {
        /* Cancelled before suspend: disarm EL2 deadline and preserve pending wake settings. */
        sleep::set_wake_time(0u);
    } else {
        if (g_armed_rel != 0u) {
            uint32_t exp = g_armed_rel;
            __atomic_compare_exchange_n(&g_wake_relative_sec, &exp, 0u, false, __ATOMIC_ACQ_REL,
                                        __ATOMIC_RELAXED);
        }
        /* Early USB input ends a sleep as Reason::Time too: only a date that has come is used up. */
        if (g_armed_cal != 0u && g_armed_cal_ct != 0u && read_cntpct() >= g_armed_cal_ct) {
            uint32_t exp = g_armed_cal;
            __atomic_compare_exchange_n(&g_wake_epoch, &exp, 0u, false, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED);
        }
    }
    g_armed_rel = 0u;
    g_armed_cal = 0u;
}

void register_schedule(IOService *svc) noexcept {
    static constexpr sleep::Hook kSleepHook = {
        "rtc",
        nullptr,
        sleep_will_sleep,
        sleep_did_wake,
    };
    static const OSSymbol *settings[4]{};
    if (!sleep::requested()) return; /* scheduled wake and start are both part of malum_sleep=1 */
    IOService *root = kpi_IOService_getPMRootDomain();
    if (!root) {
        klog("[PI5-RTC] scheduled wake/start unavailable: no IOPMrootDomain\n");
        return;
    }
    const bool wake_enabled = sleep::add_hook(kSleepHook);
    uint32_t n = 0u;
    g_sym_power_cal = kpi_OSSymbol_withCString("PowerByCalendarDate");
    if (!g_sym_power_cal) return;
    settings[n++] = g_sym_power_cal;
    if (wake_enabled) {
        g_sym_wake_cal = kpi_OSSymbol_withCString("WakeByCalendarDate");
        g_sym_wake_rel = kpi_OSSymbol_withCString("WakeRelativeToSleep");
        if (g_sym_wake_cal && g_sym_wake_rel) {
            settings[n++] = g_sym_wake_cal;
            settings[n++] = g_sym_wake_rel;
        } else {
            g_sym_wake_cal = nullptr;
            g_sym_wake_rel = nullptr;
        }
    }
    settings[n] = nullptr;
    const IOReturn rc = kpi_IOPMrootDomain_registerPMSettingController(
        root, settings, pm_setting_changed, reinterpret_cast<OSObject *>(svc), 0u, &g_pm_setting_handle);
    if (rc != kIOReturnSuccess) {
        klog("[PI5-RTC] registerPMSettingController failed (0x%x)\n", static_cast<uint32_t>(rc));
        return;
    }
    klog("[PI5-RTC] registered PM settings: PowerByCalendarDate%s\n",
         g_sym_wake_cal ? ", WakeByCalendarDate, WakeRelativeToSleep" : "");
}

} // namespace

bool read_epoch(uint32_t &out_epoch) noexcept {
    uint32_t raw = 0u;
    if (!mbox::get_rtc_reg(mbox::kRtcRegTime, &raw)) return false;
    const bool plausible = epoch_plausible(raw);
    out_epoch = plausible ? raw : kFloorEpoch;
    if (g_rtc_svc) publish_epoch(g_rtc_svc, raw);
    return true;
}

bool write_epoch(uint32_t epoch) noexcept {
    if (!mbox::set_rtc_reg(mbox::kRtcRegTime, epoch)) return false;
    if (g_rtc_svc) publish_epoch(g_rtc_svc, epoch);
    return true;
}

bool register_rtc() noexcept {
    if (g_ready) return true;
    if (!mbox::is_ready()) return false;

    uint32_t epoch = 0u;
    if (!mbox::get_rtc_reg(mbox::kRtcRegTime, &epoch)) {
        klog("[PI5-RTC] VideoCore firmware RTC mailbox tag unsupported\n");
        return false;
    }
    g_jump_guard.start(epoch, continuous_usec());

    uint32_t chg_uv = 0u, alarm_en = 0u;
    g_bbat_ok = mbox::get_rtc_reg(mbox::kRtcRegBbatVolts, &g_bbat_uv);
    (void)mbox::get_rtc_reg(mbox::kRtcRegBbatChgVoltsMin, &g_min_uv);
    const bool charge_ok = configure_charge(g_min_uv, chg_uv);
    const bool alarm_ok = mbox::get_rtc_reg(mbox::kRtcRegAlarmEnable, &alarm_en);

    retire_virtual_rtcs();

    void *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    const bool meta_ok = g_rtc_meta.init("MalumPi5RTC", &kpi_gMetaClass_IORTC, kRtcInstanceSize, rtc_alloc);
    if (mod) kpi_OSMetaClass_postModLoad(mod);
    if (!meta_ok) return false;

    g_rtc_vptr = clone_vtable(kpi_vtable_IORTC, kpi::kVtableSlotsIORTC);
    if (!g_rtc_vptr) return false;
    set_vslot(g_rtc_vptr, kpi::kSlotDtorD1, rtc_dtor_noop);
    set_vslot(g_rtc_vptr, kpi::kSlotDtorD0, rtc_dtor_noop);
    set_vslot(g_rtc_vptr, kpi::kSlotGetMetaClass, rtc_getMetaClass);
    set_vslot(g_rtc_vptr, kpi::kSlotRtcGetGMTTimeOfDay, rtc_getGMTTimeOfDay);
    set_vslot(g_rtc_vptr, kpi::kSlotRtcSetGMTTimeOfDay, rtc_setGMTTimeOfDay);
    set_vslot(g_rtc_vptr, kpi::kSlotRtcGetUTCTimeOfDay, rtc_getUTCTimeOfDay);
    set_vslot(g_rtc_vptr, kpi::kSlotRtcSetUTCTimeOfDay, rtc_setUTCTimeOfDay);
    set_vslot(g_rtc_vptr, kpi::kSlotRtcSetAlarmEnable, rtc_setAlarmEnable);

    void *obj = kpi_IOMallocData(kRtcInstanceSize);
    if (!obj) return false;
    mem_zero(obj, kRtcInstanceSize);
    auto *svc = static_cast<IOService *>(obj);
    kpi_IORTC_ctor(svc, g_rtc_meta.as_meta());
    install_vptr(svc, g_rtc_vptr);
    kpi_OSMetaClass_instanceConstructed(g_rtc_meta.as_meta());

    IOService *resources = kpi_IOService_getResourceService();
    if (!kpi_IOService_init(svc, nullptr) || !resources || !kpi_IOService_attach(svc, resources)) {
        kpi_IOFreeData(obj, kRtcInstanceSize);
        return false;
    }

    kpi_IORegistryEntry_setName(svc, "MalumPi5RTC", nullptr);
    kpi_IORegistryEntry_setPropStr(svc, "IOClass", "MalumPi5RTC");
    clear_pending(svc);
    if (publish_epoch(svc, epoch) == Battery::Low)
        klog("[PI5-RTC] battery missing or low (bbat=%u uV%s min=%u uV plausible=%u)\n", g_bbat_uv,
             g_bbat_ok ? "" : " unread", g_min_uv, epoch_plausible(epoch));
    if (g_bbat_ok) kpi_IORegistryEntry_setPropU64(svc, "RTCBatteryMicrovolts", g_bbat_uv, 32u);
    if (g_min_uv) kpi_IORegistryEntry_setPropU64(svc, "RTCChargeMinMicrovolts", g_min_uv, 32u);
    if (charge_ok) kpi_IORegistryEntry_setPropU64(svc, "RTCChargeMicrovolts", chg_uv, 32u);
    if (g_alarm_prop.wrote(alarm_ok, alarm_en))
        kpi_IORegistryEntry_setPropU64(svc, "RTCAlarmEnabled", g_alarm_prop.value, 32u);

    kpi_IOService_start(svc, resources);
    kpi_IOService_registerService(svc, 0u);
    kpi_IOService_publishResource("IORTC", reinterpret_cast<OSObject *>(svc));

    g_rtc_svc = svc;
    g_ready = true;
    register_schedule(svc);

    // Re-run XNU calendar initialization so wall-clock, boottime, and commpage
    // immediately sync from the physical DA9091 PMIC RTC before launchd starts.
    kpi_clock_initialize_calendar();
    klog("[PI5-RTC] ONLINE! DA9091 PMIC IORTC epoch=%u%s bbat=%u uV%s chg=%u uV%s alarm=%u%s\n", epoch,
         epoch_plausible(epoch) ? "" : " (using build floor)", g_bbat_uv, g_bbat_ok ? "" : " (unread)",
         chg_uv, charge_ok ? "" : " (unread)", alarm_en & 1u, alarm_ok ? "" : " (unread)");
    return true;
}

void before_power_off() noexcept {
    if (!g_ready || !mbox::is_ready()) return;
    const uint32_t when = __atomic_load_n(&g_power_on_epoch, __ATOMIC_ACQUIRE);
    if (!when) return;

    uint32_t rtc_now = 0u;
    const bool rtc_ok = mbox::get_rtc_reg(mbox::kRtcRegTime, &rtc_now);
    switch (check_power_on(when, rtc_now, rtc_ok)) {
    case PowerOnAlarm::None:
        return;
    case PowerOnAlarm::InvalidClock:
        klog("[PI5-RTC] no scheduled start: DA9091 clock invalid or unreadable (raw=%u ok=%u)\n", rtc_now,
             rtc_ok ? 1u : 0u);
        return;
    case PowerOnAlarm::Past:
        klog("[PI5-RTC] no scheduled start: %u has passed (rtc=%u)\n", when, rtc_now);
        return;
    case PowerOnAlarm::Ready:
        break;
    }

    uint32_t held = 0u, enabled = 0u;
    const bool armed =
        mbox::set_rtc_reg(mbox::kRtcRegAlarmPending, 1u) && mbox::set_rtc_reg(mbox::kRtcRegAlarm, when) &&
        mbox::set_rtc_reg(mbox::kRtcRegAlarmEnable, 1u) && mbox::get_rtc_reg(mbox::kRtcRegAlarm, &held) &&
        held == when && mbox::get_rtc_reg(mbox::kRtcRegAlarmEnable, &enabled) && (enabled & 1u) != 0u;
    if (armed) {
        klog("[PI5-RTC] scheduled start armed for epoch=%u (in %u s; requires POWER_OFF_ON_HALT=1 in Pi 5 "
             "EEPROM)\n",
             when, when - rtc_now);
    } else {
        (void)mbox::set_rtc_reg(mbox::kRtcRegAlarmEnable, 0u);
        klog("[PI5-RTC] scheduled start failed: firmware did not confirm DA9091 alarm for epoch=%u\n", when);
    }
}

} // namespace malum::rtc
