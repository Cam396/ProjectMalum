// SPDX-License-Identifier: MIT
/* RTC policy, calendar conversion, and wake counter math.
 * Scheduled power-on design ported from Pectin b508a96be (github.com/Cosmo/pectin, MIT,
 * Copyright (c) 2026 pectin contributors). */
#pragma once

#include <stdint.h>

namespace malum::rtc {

enum class Charge { Absent, Invalid, Voltage, Max };

struct ChargeRequest {
    Charge mode;
    uint32_t uv;

    /* Zero means no register write. Both limits must come from firmware. */
    constexpr uint32_t clamp(uint32_t min_uv, uint32_t max_uv) const noexcept {
        if (!min_uv || min_uv > max_uv) return 0;
        if (mode == Charge::Max) return max_uv;
        if (mode != Charge::Voltage || !uv) return 0;
        if (uv < min_uv) return min_uv;
        return uv > max_uv ? max_uv : uv;
    }
};

/* PE_parse_boot_argn coerces bare options to 1 and accepts numeric suffixes.
 * Require one literal assignment in the NUL-terminated PE_boot_args string. */
inline ChargeRequest charge_request(const char *args) noexcept {
    constexpr char name[] = "malum_rtc_charge";
    constexpr ChargeRequest invalid{Charge::Invalid, 0};
    ChargeRequest request{Charge::Absent, 0};
    while (args && *args) {
        if (*args == ' ' || *args == '\t') {
            ++args;
            continue;
        }
        const char *p = args;
        while (*args && *args != ' ' && *args != '\t')
            ++args;
        unsigned i = 0;
        while (name[i] && p != args && *p == name[i]) {
            ++p;
            ++i;
        }
        if (name[i] || (p != args && *p != '=')) continue;
        if (p == args || request.mode != Charge::Absent) return invalid;
        ++p;
        if (args - p == 3 && p[0] == 'm' && p[1] == 'a' && p[2] == 'x') {
            request.mode = Charge::Max;
            continue;
        }
        uint32_t uv = 0;
        for (; p != args; ++p) {
            if (*p < '0' || *p > '9') return invalid;
            const uint32_t digit = *p - '0';
            if (uv > (UINT32_MAX - digit) / 10u) return invalid;
            uv = uv * 10u + digit;
        }
        if (!uv) return invalid;
        request = {Charge::Voltage, uv};
    }
    return request;
}

enum class Battery { Unknown, Low, Good };

constexpr Battery battery_state(bool plausible, uint32_t uv, uint32_t min_uv, bool voltage_ok) noexcept {
    if (!plausible) return Battery::Low;
    if (!voltage_ok || !min_uv) return Battery::Unknown;
    return uv < min_uv ? Battery::Low : Battery::Good;
}

inline constexpr uint32_t kFloorEpoch = 1796083200u;

/* A date this far past the build floor is a wrong clock, not an old build. */
inline constexpr uint32_t kCeilingEpoch = kFloorEpoch + 5u * 365u * 86400u;

constexpr bool epoch_plausible(uint32_t epoch) noexcept {
    return epoch >= kFloorEpoch && epoch <= kCeilingEpoch;
}

struct AlarmEnableProp {
    uint32_t value{0u};
    bool published{false};

    constexpr bool wrote(bool ok, uint32_t enable) noexcept {
        if (!ok) return false;
        const uint32_t next = enable & 1u;
        if (published && value == next) return false;
        value = next;
        published = true;
        return true;
    }
};

/* Write-back debounce for setGMTTimeOfDay/setUTCTimeOfDay. timed and NTP retry their adjustments
 * in bursts, and each write is a VideoCore mailbox round trip. Within kWriteDebounceUs of the last
 * write, skip one that lands less than kWriteStepSec from where the RTC already is (the last value
 * written plus the elapsed time, rounded to whole seconds). A real step, such as the first NTP sync
 * or a change in System Settings, is always written. The first write and any after the window are
 * always written. Follows Pectin's WriteLimiter (github.com/Cosmo/pectin, drivers/rtc/rtc_bcm2712.hpp,
 * 3c57ff2) by Cosmo. */
inline constexpr uint64_t kWriteDebounceUs = 5000000ULL;
inline constexpr uint32_t kWriteStepSec = 2u;

struct WriteLimiter {
    bool written{false};
    uint32_t last_epoch{0u};
    uint64_t last_us{0u};

    constexpr bool should_write(uint32_t epoch, uint64_t now_us) const noexcept {
        if (!written || now_us < last_us) return true;
        const uint64_t elapsed_us = now_us - last_us;
        if (elapsed_us >= kWriteDebounceUs) return true;
        const uint64_t predicted = static_cast<uint64_t>(last_epoch) + (elapsed_us + 500000ULL) / 1000000ULL;
        const uint64_t diff = epoch >= predicted ? epoch - predicted : predicted - epoch;
        return diff >= kWriteStepSec;
    }

    constexpr void record(uint32_t epoch, uint64_t now_us) noexcept {
        written = true;
        last_epoch = epoch;
        last_us = now_us;
    }
};

/* Keeps a sudden jump far into the future out of the RTC, where it would survive a restart. Only the RTC
 * is protected: the running clock follows whoever set it. Applies only if the RTC was plausible at boot,
 * so a board without the RTC cell stores its first network time however long it was off.
 * Jumps are measured from the time at boot plus the time since, not from the RTC as it is now: timed
 * first sets the clock back to its last saved time, and after some weeks without power the network time
 * that follows would look like a jump. Writes that go back are always stored: a real correction cannot
 * be told from timed's saved time. */
inline constexpr uint32_t kMaxForwardSec = 30u * 86400u;

struct JumpGuard {
    bool armed{false};
    uint32_t boot_epoch{0u};
    uint64_t boot_us{0u};

    constexpr void start(uint32_t raw_epoch, uint64_t now_us) noexcept {
        armed = epoch_plausible(raw_epoch);
        boot_epoch = raw_epoch;
        boot_us = now_us;
    }

    constexpr bool may_store(uint32_t epoch, uint64_t now_us) const noexcept {
        if (!armed) return true;
        const uint64_t elapsed = now_us > boot_us ? (now_us - boot_us) / 1000000ULL : 0u;
        return epoch <= static_cast<uint64_t>(boot_epoch) + elapsed + kMaxForwardSec;
    }
};

/* IOPMCalendarStruct (IOKit/pwr_mgt/IOPM.h): UTC calendar date from IOPMrootDomain.
 * All-zero (year == 0) cancels the scheduled event. */
struct CalendarDate {
    uint32_t year;
    uint8_t month;
    uint8_t day;
    uint8_t hour;
    uint8_t minute;
    uint8_t second;
    uint8_t selector;
    uint8_t padding[2];
};
static_assert(sizeof(CalendarDate) == 12u);

constexpr uint8_t days_in_month(uint32_t year, uint8_t month) noexcept {
    constexpr uint8_t kDays[12] = {31u, 28u, 31u, 30u, 31u, 30u, 31u, 31u, 30u, 31u, 30u, 31u};
    if (month < 1u || month > 12u) return 0u;
    if (month == 2u) {
        const bool leap = (year % 4u == 0u) && ((year % 100u != 0u) || (year % 400u == 0u));
        return leap ? 29u : 28u;
    }
    return kDays[month - 1u];
}

/* Convert a UTC IOPMCalendarStruct to a 32-bit Unix epoch. Returns 0 for cancellation (all zero),
 * invalid calendar fields, or dates outside 1970-01-01..2106-02-07 06:28:15 UTC. */
constexpr uint32_t calendar_to_epoch(const CalendarDate &d) noexcept {
    if (d.year < 1970u || d.year > 2106u || d.month < 1u || d.month > 12u || d.day < 1u ||
        d.day > days_in_month(d.year, d.month) || d.hour > 23u || d.minute > 59u || d.second > 59u)
        return 0u;
    const uint32_t y = d.year - (d.month <= 2u ? 1u : 0u);
    const uint32_t era = y / 400u;
    const uint32_t yoe = y - era * 400u;
    const uint32_t m_adj = d.month > 2u ? static_cast<uint32_t>(d.month - 3u)
                                        : static_cast<uint32_t>(d.month + 9u);
    const uint32_t doy = (153u * m_adj + 2u) / 5u + d.day - 1u;
    const uint32_t doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    const uint64_t days = static_cast<uint64_t>(era) * 146097ULL + doe - 719468ULL;
    const uint64_t secs = days * 86400ULL + static_cast<uint64_t>(d.hour) * 3600ULL +
                          static_cast<uint64_t>(d.minute) * 60ULL + d.second;
    return secs <= 0xFFFFFFFFULL ? static_cast<uint32_t>(secs) : 0u;
}

/* Seconds until a scheduled calendar wake, or 0 if unset or already past. */
constexpr uint64_t seconds_until(uint32_t target_epoch, uint64_t now_epoch) noexcept {
    if (!target_epoch || static_cast<uint64_t>(target_epoch) <= now_epoch) return 0u;
    return static_cast<uint64_t>(target_epoch) - now_epoch;
}

/* Choose the wake delay for the next sleep. Relative wake (WakeRelativeToSleep, e.g. pmset
 * relative wake) takes precedence over a calendar wake, matching IOPMrootDomain::recordRTCAlarm. */
constexpr uint64_t select_wake_seconds(uint32_t relative_secs, uint32_t calendar_epoch,
                                       uint64_t now_epoch) noexcept {
    if (relative_secs != 0u) return relative_secs;
    return seconds_until(calendar_epoch, now_epoch);
}

/* Convert a wait in seconds to the target CNTPCT_EL0 counter value for the sleep wake timer.
 * Returns 0 (no wake time) if wait_secs or cntfrq_hz is 0, or if the product/sum would overflow. */
constexpr uint64_t wake_counter(uint64_t now_cntpct, uint64_t cntfrq_hz, uint64_t wait_secs) noexcept {
    if (wait_secs == 0u || cntfrq_hz == 0u) return 0u;
    if (wait_secs > UINT64_MAX / cntfrq_hz) return 0u;
    const uint64_t delta = wait_secs * cntfrq_hz;
    if (now_cntpct > UINT64_MAX - delta) return 0u;
    return now_cntpct + delta;
}

enum class PowerOnAlarm { None, Past, InvalidClock, Ready };

/* Check whether a scheduled power-on epoch can be armed against the hardware RTC counter. */
constexpr PowerOnAlarm check_power_on(uint32_t target_epoch, uint32_t rtc_now, bool rtc_ok) noexcept {
    if (!target_epoch) return PowerOnAlarm::None;
    if (!rtc_ok || !epoch_plausible(rtc_now)) return PowerOnAlarm::InvalidClock;
    if (target_epoch <= rtc_now) return PowerOnAlarm::Past;
    return PowerOnAlarm::Ready;
}

} // namespace malum::rtc
