// SPDX-License-Identifier: MIT
/* NVMe sleep/wake power-state transitions (lives in RX2 via FAR_TEXT_SOURCES).
 * Sources: NVM Express Base Specification (Set/Get Features, Feature Identifier 02h Power
 * Management; Identify Controller NPSS + power state descriptors) and core/kext/nvme_drive.hpp. */

#include "nvme_sleep.hpp"

#include "boot_device.hpp"
#include "nvme_drive.hpp"
#include "nvme_sleep_policy.hpp"
#include "vma2_kpi.hpp"

namespace malum::nvme_sleep {

namespace {

Session g_session{};

struct KextOps {
    bool enabled() const noexcept { return is_enabled(kpi_PE_boot_args(), bootdev::firmware_cmdline()); }
    bool is_online() const noexcept { return nvme::is_online(); }
    bool flush_cache() const noexcept { return nvme::flush_cache(); }
    const uint8_t *identify_controller() const noexcept { return nvme::identify_controller(); }
    uint64_t cmd_timeout_us() const noexcept { return nvme::admin_cmd_timeout_us(); }
    CmdResult set_power_state(uint8_t ps) const noexcept {
        /* Set Features (09h): CDW10 = FID 02h (SV=0), CDW11 = PS (WH=0). */
        return nvme::feature_cmd(true, kFeatPowerManagement, static_cast<uint32_t>(ps & kPsMask));
    }
    CmdResult get_power_state() const noexcept {
        /* Get Features (0Ah): CDW10 = FID 02h (SEL=0 current). */
        return nvme::feature_cmd(false, kFeatPowerManagement, 0u);
    }
};

} // namespace

void will_sleep() noexcept {
    KextOps ops{};
    const SleepOutcome out = g_session.will_sleep(ops);
    switch (out.outcome) {
    case Outcome::SkippedDisabled:
    case Outcome::SkippedOffline:
        return;
    case Outcome::SkippedFlushFailed:
        klog("[malum:sleep] nvme cache flush failed\n");
        return;
    case Outcome::SkippedNoState:
        klog("[malum:nvme-sleep] sleep: no eligible non-operational power state\n");
        return;
    case Outcome::SetOk:
        klog("[malum:nvme-sleep] sleep: PS%u set (max %u uW, lat %u us)\n",
             static_cast<unsigned>(out.chosen.index), out.chosen.microwatts, out.chosen.latency_us);
        return;
    case Outcome::SetRefused:
        klog("[malum:nvme-sleep] sleep: PS%u refused (status=0x%04x)\n",
             static_cast<unsigned>(out.chosen.index), static_cast<unsigned>(out.nvme_status));
        return;
    case Outcome::SetTimeout:
        klog("[malum:nvme-sleep] sleep: PS%u timed out\n", static_cast<unsigned>(out.chosen.index));
        return;
    case Outcome::SetOffline:
        klog("[malum:nvme-sleep] sleep: drive offline, skipped PS%u\n",
             static_cast<unsigned>(out.chosen.index));
        return;
    }
}

void did_wake() noexcept {
    KextOps ops{};
    const WakeOutcome out = g_session.did_wake(ops);
    switch (out.outcome) {
    case Outcome::SkippedDisabled:
    case Outcome::SkippedOffline:
    case Outcome::SkippedFlushFailed:
    case Outcome::SkippedNoState:
        return;
    case Outcome::SetOk:
        switch (out.readback_status) {
        case CmdStatus::Ok:
            klog("[malum:nvme-sleep] wake: PS0 set, readback PS%u (was PS%u)\n",
                 static_cast<unsigned>(out.readback_ps), static_cast<unsigned>(out.from_ps));
            return;
        case CmdStatus::Refused:
            klog("[malum:nvme-sleep] wake: PS0 set, readback refused (status=0x%04x, was PS%u)\n",
                 static_cast<unsigned>(out.readback_nvme_status), static_cast<unsigned>(out.from_ps));
            return;
        case CmdStatus::Timeout:
            klog("[malum:nvme-sleep] wake: PS0 set, readback timed out (was PS%u)\n",
                 static_cast<unsigned>(out.from_ps));
            return;
        case CmdStatus::Offline:
            klog("[malum:nvme-sleep] wake: PS0 set, readback offline (was PS%u)\n",
                 static_cast<unsigned>(out.from_ps));
            return;
        }
        return;
    case Outcome::SetRefused:
        if (out.readback_status == CmdStatus::Ok) {
            klog("[malum:nvme-sleep] wake: PS0 refused (status=0x%04x, readback PS%u, was PS%u)\n",
                 static_cast<unsigned>(out.set_nvme_status), static_cast<unsigned>(out.readback_ps),
                 static_cast<unsigned>(out.from_ps));
        } else {
            klog("[malum:nvme-sleep] wake: PS0 refused (status=0x%04x, readback failed, was PS%u)\n",
                 static_cast<unsigned>(out.set_nvme_status), static_cast<unsigned>(out.from_ps));
        }
        return;
    case Outcome::SetTimeout:
        klog("[malum:nvme-sleep] wake: PS0 timed out (was PS%u)\n", static_cast<unsigned>(out.from_ps));
        return;
    case Outcome::SetOffline:
        klog("[malum:nvme-sleep] wake: drive offline, skipped PS0 (was PS%u)\n",
             static_cast<unsigned>(out.from_ps));
        return;
    }
}

} // namespace malum::nvme_sleep
