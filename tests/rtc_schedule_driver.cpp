// SPDX-License-Identifier: MIT
/* Host test of rtc_bcm2712.cpp scheduled wake (EL2 CNTPCT) and scheduled power-on (DA9091 alarm). */
#include "rtc_bcm2712.hpp"
#include "rtc_policy.hpp"
#include "sleep_pi5.hpp"
#include "vc_mailbox.hpp"
#include "vma2_kpi.hpp"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

using namespace malum;

struct malum::OSMetaClass {
    uint64_t vtable;
};
struct malum::OSSymbol {
    std::string name;
};

namespace {

struct FakeObj {
    const char *kind;
    const void *bytes;
    unsigned int len;
    uint64_t num;
};

void check(bool ok, int line) {
    if (!ok) {
        std::fprintf(stderr, "rtc_schedule_driver FAIL at line %d\n", line);
        std::abort();
    }
}
#define CHECK(expr) check((expr), __LINE__)

int g_resources = 0;
int g_root_domain = 0;
IOService *g_started_svc = nullptr;
uint32_t g_rtc_regs[8]{};
uint32_t g_rtc_write_count[8]{};
uint32_t g_rtc_refuse_write_mask = 0u;
bool g_rtc_read_fail = false;

bool g_sleep_requested = false;
bool g_hook_added = false;
sleep::Hook g_hook{};
uint64_t g_last_wake_time = 0xDEADBEEFULL;
int g_set_wake_calls = 0;

uint64_t g_cntpct = 1000000ULL;
uint64_t g_cntfrq = 54000000ULL;
unsigned long g_cal_secs = 1798460000UL;
uint32_t g_cal_us = 0u;

std::vector<OSSymbol> g_symbols;
std::vector<std::string> g_registered_settings;
IOReturn (*g_pm_cb)(OSObject *, const OSSymbol *, OSObject *, uintptr_t) = nullptr;
OSObject *g_pm_target = nullptr;
uintptr_t g_pm_refcon = 0u;
std::string g_logs;

const OSSymbol *find_symbol(const char *name) {
    for (const auto &s : g_symbols) {
        if (s.name == name) return &s;
    }
    return nullptr;
}

} // namespace

namespace malum::rtc {
uint64_t host_test_cntpct() noexcept {
    return g_cntpct;
}
uint64_t host_test_cntfrq() noexcept {
    return g_cntfrq;
}
} // namespace malum::rtc

namespace malum::mbox {
bool is_ready() noexcept {
    return true;
}
bool get_rtc_reg(uint32_t reg_id, uint32_t *out_val) noexcept {
    if (g_rtc_read_fail || reg_id >= 8u || !out_val) return false;
    *out_val = g_rtc_regs[reg_id];
    return true;
}
bool set_rtc_reg(uint32_t reg_id, uint32_t val) noexcept {
    if (reg_id >= 8u) return false;
    ++g_rtc_write_count[reg_id];
    if (g_rtc_refuse_write_mask & (1u << reg_id)) return false;
    if (reg_id == kRtcRegAlarmPending && val == 1u) {
        g_rtc_regs[reg_id] = 0u;
    } else {
        g_rtc_regs[reg_id] = val;
    }
    return true;
}
} // namespace malum::mbox

namespace malum::sleep {
bool requested() noexcept {
    return g_sleep_requested;
}
bool add_hook(const Hook &hook) noexcept {
    g_hook_added = true;
    g_hook = hook;
    return true;
}
void set_wake_time(uint64_t counter) noexcept {
    g_last_wake_time = counter;
    ++g_set_wake_calls;
}
} // namespace malum::sleep

extern "C" {
const OSMetaClass kpi_gMetaClass_IORTC{1};
const uint64_t kpi_vtable_OSMetaClass[320]{};
const uint64_t kpi_vtable_IORTC[2 + kpi::kVtableSlotsIORTC]{};

void *kpi_OSMetaClass_preModLoad(const char *) {
    return &g_resources;
}
int kpi_OSMetaClass_postModLoad(void *) {
    return 0;
}
void kpi_OSMetaClass_ctor(OSMetaClass *, const char *, const OSMetaClass *, unsigned) {}
void kpi_OSMetaClass_instanceConstructed(const OSMetaClass *) {}
void *kpi_IOMallocData(size_t n) {
    return std::malloc(n);
}
void kpi_IOFreeData(void *p, size_t) {
    std::free(p);
}
void kpi_clock_get_uptime(uint64_t *out) {
    *out = 5000000000ULL;
}
void kpi_absolutetime_to_nanoseconds(uint64_t t, uint64_t *out) {
    *out = t;
}
void kpi_clock_get_calendar_microtime(unsigned long *secs, uint32_t *us) {
    *secs = g_cal_secs;
    *us = g_cal_us;
}
char *kpi_PE_boot_args(void) {
    static char empty[] = "";
    return empty;
}
void malum_darwin_iolog_tramp(const char *fmt, const uint64_t *, size_t) {
    if (fmt) {
        g_logs += fmt;
    }
}
IOService *kpi_IOService_getResourceService() {
    return reinterpret_cast<IOService *>(&g_resources);
}
IOService *kpi_IOService_getPMRootDomain() {
    return reinterpret_cast<IOService *>(&g_root_domain);
}
void kpi_IORTC_ctor(IOService *, const OSMetaClass *) {}
bool kpi_IOService_init(IOService *, OSDictionary *) {
    return true;
}
bool kpi_IOService_attach(IOService *, IOService *) {
    return true;
}
bool kpi_IOService_start(IOService *svc, IOService *) {
    g_started_svc = svc;
    return true;
}
void kpi_IOService_registerService(IOService *, IOOptionBits) {}
void kpi_IOService_publishResource(const char *, OSObject *) {}
void kpi_clock_initialize_calendar() {}
void kpi_IORegistryEntry_setName(void *, const char *, const IORegistryPlane *) {}
bool kpi_IORegistryEntry_setPropStr(void *, const char *, const char *) {
    return true;
}
bool kpi_IORegistryEntry_setPropU64(void *, const char *, uint64_t, unsigned) {
    return true;
}
OSDictionary *kpi_IOService_serviceMatching(const char *, OSDictionary *) {
    return nullptr;
}
IOService *kpi_IOService_copyMatchingService(OSDictionary *) {
    return nullptr;
}
bool kpi_IOService_terminate(IOService *, IOOptionBits) {
    return false;
}
void kpi_OSObject_release(const OSObject *) {}

const OSSymbol *kpi_OSSymbol_withCString(const char *cString) {
    if (const OSSymbol *existing = find_symbol(cString)) return existing;
    g_symbols.reserve(16);
    g_symbols.push_back(OSSymbol{cString});
    return &g_symbols.back();
}

IOReturn kpi_IOPMrootDomain_registerPMSettingController(IOService *root, const OSSymbol *settings[],
                                                        IOReturn (*changed)(OSObject *, const OSSymbol *,
                                                                            OSObject *, uintptr_t),
                                                        OSObject *target, uintptr_t refcon,
                                                        OSObject **handle) {
    CHECK(root == reinterpret_cast<IOService *>(&g_root_domain));
    g_registered_settings.clear();
    for (unsigned i = 0u; settings && settings[i]; ++i) {
        g_registered_settings.push_back(settings[i]->name);
    }
    g_pm_cb = changed;
    g_pm_target = target;
    g_pm_refcon = refcon;
    if (handle) *handle = reinterpret_cast<OSObject *>(&g_root_domain);
    return kIOReturnSuccess;
}

const OSObject *kpi_OSMetaClassBase_metaCast(const OSObject *self, const char *className) {
    const auto *obj = reinterpret_cast<const FakeObj *>(self);
    return (obj && std::strcmp(obj->kind, className) == 0) ? self : nullptr;
}
const void *kpi_OSData_getBytesNoCopy(const OSObject *data) {
    return reinterpret_cast<const FakeObj *>(data)->bytes;
}
unsigned int kpi_OSData_getLength(const OSObject *data) {
    return reinterpret_cast<const FakeObj *>(data)->len;
}
uint64_t kpi_OSNumber_unsigned64BitValue(const OSObject *self) {
    return reinterpret_cast<const FakeObj *>(self)->num;
}
} // extern "C"

static IOReturn send_date(const char *setting, const rtc::CalendarDate &d) {
    FakeObj obj{"OSData", &d, sizeof(d), 0u};
    return g_pm_cb(g_pm_target, find_symbol(setting), reinterpret_cast<OSObject *>(&obj), g_pm_refcon);
}

static IOReturn send_num(const char *setting, uint64_t v) {
    FakeObj obj{"OSNumber", nullptr, 0u, v};
    return g_pm_cb(g_pm_target, find_symbol(setting), reinterpret_cast<OSObject *>(&obj), g_pm_refcon);
}

int main(int argc, char **argv) {
    CHECK(argc == 2);
    const std::string mode = argv[1];
    g_rtc_regs[mbox::kRtcRegTime] = 1798460000u;
    g_rtc_regs[mbox::kRtcRegBbatVolts] = 3000000u;
    g_rtc_regs[mbox::kRtcRegBbatChgVoltsMin] = 1300000u;
    g_sleep_requested = (mode != "no_sleep");

    CHECK(rtc::register_rtc());

    if (mode == "no_sleep") {
        /* Without malum_sleep=1 macOS is offered neither a wake time nor a start time. */
        CHECK(!g_hook_added && g_pm_cb == nullptr && g_registered_settings.empty());
        return 0;
    }
    CHECK(g_pm_cb != nullptr);

    if (mode == "with_sleep") {
        CHECK(g_hook_added && g_hook.will_sleep != nullptr && g_hook.did_wake != nullptr);
        CHECK(g_registered_settings.size() == 3u);
        CHECK(g_registered_settings[0] == "PowerByCalendarDate");
        CHECK(g_registered_settings[1] == "WakeByCalendarDate");
        CHECK(g_registered_settings[2] == "WakeRelativeToSleep");

        /* pmset relative wake 90 -> cancelled sleep clears EL2 deadline and preserves relative wake. */
        CHECK(send_num("WakeRelativeToSleep", 90u) == kIOReturnSuccess);
        g_cntpct = 123456ULL;
        g_cntfrq = 54000000ULL;
        g_hook.will_sleep(sleep::Kind::Light);
        CHECK(g_set_wake_calls == 1);
        CHECK(g_last_wake_time == 123456ULL + 90ULL * 54000000ULL);
        g_hook.did_wake(sleep::Kind::Light, sleep::Reason::Never);
        CHECK(g_last_wake_time == 0u);

        /* Retry sleep after cancellation still arms the preserved 90 s wake; real wake consumes it. */
        g_hook.will_sleep(sleep::Kind::Light);
        CHECK(g_last_wake_time == 123456ULL + 90ULL * 54000000ULL);
        g_hook.did_wake(sleep::Kind::Light, sleep::Reason::Time);

        /* Second sleep without a new relative wake arms nothing (0). */
        g_hook.will_sleep(sleep::Kind::Light);
        CHECK(g_last_wake_time == 0u);
        g_hook.did_wake(sleep::Kind::Light, sleep::Reason::Button);

        /* Calendar wake: 2026-12-28 13:24:59 UTC == 1798464299 (4299 s after g_cal_secs=1798460000). */
        const rtc::CalendarDate wake_date{2026, 12, 28, 13, 24, 59, 0, {}};
        CHECK(send_date("WakeByCalendarDate", wake_date) == kIOReturnSuccess);
        g_cal_secs = 1798460000UL;
        g_cal_us = 500000u;
        g_cntpct = 5000ULL;
        g_hook.will_sleep(sleep::Kind::Light);
        CHECK(g_last_wake_time == 5000ULL + 4299ULL * 54000000ULL - 27000000ULL);
        g_hook.did_wake(sleep::Kind::Light, sleep::Reason::Never);
        CHECK(g_last_wake_time == 0u);
        g_cal_us = 0u;

        /* Relative wake overrides calendar wake; real wake consumes relative wake only. */
        CHECK(send_num("WakeRelativeToSleep", 15u) == kIOReturnSuccess);
        g_hook.will_sleep(sleep::Kind::Light);
        CHECK(g_last_wake_time == 5000ULL + 15ULL * 54000000ULL);
        g_hook.did_wake(sleep::Kind::Light, sleep::Reason::Time);

        /* Due calendar wake arms immediate wake (now_ct) and consumes g_wake_epoch. */
        g_cal_secs = 1798464299UL;
        g_hook.will_sleep(sleep::Kind::Light);
        CHECK(g_last_wake_time == 5000ULL);
        g_hook.did_wake(sleep::Kind::Light, sleep::Reason::Time);
        g_hook.will_sleep(sleep::Kind::Light);
        CHECK(g_last_wake_time == 0u);
        g_hook.did_wake(sleep::Kind::Light, sleep::Reason::Button);

        /* A date that passed long ago, while macOS was awake, doesn't end the next sleep. */
        CHECK(send_date("WakeByCalendarDate", wake_date) == kIOReturnSuccess);
        g_cal_secs = 1798464299UL + 3600UL;
        g_hook.will_sleep(sleep::Kind::Light);
        CHECK(g_last_wake_time == 0u);
        g_hook.did_wake(sleep::Kind::Light, sleep::Reason::Button);

        /* Early USB input ends a sleep as Reason::Time: the date is still to come, so it stays. */
        g_cal_secs = 1798460000UL;
        CHECK(send_date("WakeByCalendarDate", wake_date) == kIOReturnSuccess);
        g_hook.will_sleep(sleep::Kind::Light);
        g_hook.did_wake(sleep::Kind::Light, sleep::Reason::Time);

        /* A future calendar wake that has come is used up. */
        g_hook.will_sleep(sleep::Kind::Light);
        CHECK(g_last_wake_time == 5000ULL + 4299ULL * 54000000ULL);
        g_cntpct = 5000ULL + 4299ULL * 54000000ULL;
        g_hook.did_wake(sleep::Kind::Light, sleep::Reason::Time);
        g_cal_secs = 1798464300UL;
        g_hook.will_sleep(sleep::Kind::Light);
        CHECK(g_last_wake_time == 0u);
        g_hook.did_wake(sleep::Kind::Light, sleep::Reason::Button);

        /* Cancellation (all zero) succeeds and clears wake. */
        CHECK(send_date("WakeByCalendarDate", wake_date) == kIOReturnSuccess);
        g_cal_secs = 1798460000UL;
        CHECK(send_date("WakeByCalendarDate", rtc::CalendarDate{}) == kIOReturnSuccess);
        g_hook.will_sleep(sleep::Kind::Light);
        CHECK(g_last_wake_time == 0u);

        /* Malformed arguments rejected cleanly. */
        FakeObj short_data{"OSData", &wake_date, 4u, 0u};
        CHECK(g_pm_cb(g_pm_target, find_symbol("WakeByCalendarDate"),
                      reinterpret_cast<OSObject *>(&short_data), g_pm_refcon) == kIOReturnBadArgument);
        CHECK(send_date("WakeByCalendarDate", rtc::CalendarDate{2026, 2, 29, 0, 0, 0, 0, {}}) ==
              kIOReturnBadArgument);
        CHECK(send_num("WakeRelativeToSleep", 0x100000000ULL) == kIOReturnBadArgument);
        FakeObj wrong_type{"OSData", &wake_date, sizeof(wake_date), 0u};
        CHECK(g_pm_cb(g_pm_target, find_symbol("WakeRelativeToSleep"),
                      reinterpret_cast<OSObject *>(&wrong_type), g_pm_refcon) == kIOReturnBadArgument);

        /* After >30 days of sleep (CNTPCT advances while uptime stays paused), RTC stores succeed. */
        CHECK(g_started_svc != nullptr);
        const uint64_t sleep_secs = 31ULL * 86400ULL;
        g_cntpct = 1000000ULL + sleep_secs * g_cntfrq;
        const uint32_t after_sleep = 1798460000u + static_cast<uint32_t>(sleep_secs);
        auto **vtbl = *reinterpret_cast<void ***>(g_started_svc);
        auto set_gmt = reinterpret_cast<void (*)(void *, long)>(vtbl[kpi::kSlotRtcSetGMTTimeOfDay]);
        set_gmt(g_started_svc, static_cast<long>(after_sleep));
        CHECK(g_rtc_regs[mbox::kRtcRegTime] == after_sleep);
        return 0;
    }

    if (mode == "power_on") {
        /* Unset power-on touches zero alarm registers on shutdown. */
        const uint32_t w_alarm_0 = g_rtc_write_count[mbox::kRtcRegAlarm];
        const uint32_t w_en_0 = g_rtc_write_count[mbox::kRtcRegAlarmEnable];
        rtc::before_power_off();
        CHECK(g_rtc_write_count[mbox::kRtcRegAlarm] == w_alarm_0);
        CHECK(g_rtc_write_count[mbox::kRtcRegAlarmEnable] == w_en_0);

        /* Valid future power-on date programs DA9091 alarm and logs POWER_OFF_ON_HALT=1. */
        const rtc::CalendarDate target{2026, 12, 28, 13, 24, 59, 0, {}}; /* 1798464299 */
        CHECK(send_date("PowerByCalendarDate", target) == kIOReturnSuccess);
        g_rtc_regs[mbox::kRtcRegAlarmPending] = 1u;
        g_logs.clear();
        rtc::before_power_off();
        CHECK(g_rtc_regs[mbox::kRtcRegAlarmPending] == 0u);
        CHECK(g_rtc_regs[mbox::kRtcRegAlarm] == 1798464299u);
        CHECK(g_rtc_regs[mbox::kRtcRegAlarmEnable] == 1u);
        CHECK(g_logs.find("POWER_OFF_ON_HALT=1") != std::string::npos);

        /* Past target does not rewrite alarm registers. */
        g_rtc_regs[mbox::kRtcRegTime] = 1798464300u;
        const uint32_t w_alarm_1 = g_rtc_write_count[mbox::kRtcRegAlarm];
        rtc::before_power_off();
        CHECK(g_rtc_write_count[mbox::kRtcRegAlarm] == w_alarm_1);

        /* Implausible (battery-less) RTC does not arm alarm. */
        g_rtc_regs[mbox::kRtcRegTime] = 42u;
        rtc::before_power_off();
        CHECK(g_rtc_write_count[mbox::kRtcRegAlarm] == w_alarm_1);

        /* Firmware failure on alarm enable leaves alarm disabled. */
        g_rtc_regs[mbox::kRtcRegTime] = 1798460000u;
        g_rtc_regs[mbox::kRtcRegAlarmEnable] = 0u;
        g_rtc_refuse_write_mask = 1u << mbox::kRtcRegAlarmEnable;
        rtc::before_power_off();
        CHECK(g_rtc_regs[mbox::kRtcRegAlarmEnable] == 0u);
        return 0;
    }

    return 2;
}
