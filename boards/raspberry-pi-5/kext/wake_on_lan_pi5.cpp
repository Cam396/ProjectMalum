/* Leaves the note for stage 1's Wake on LAN listener (see wake_on_lan_pi5.hpp). */

#include "wake_on_lan_pi5.hpp"
#include "../boot/wol_packet.h"
#include "boot_device.hpp"
#include "eth_rp1_macb.hpp"
#include "eth_sleep_policy.hpp"
#include "vma2_kpi.hpp"

namespace malum::wol {

namespace {

constexpr uint64_t kPsciSystemReset = 0x84000009ull;
constexpr const char kFeature[] = "WakeOnMagicPacket";
constexpr uint32_t kOnAnyPower = 7u;      /* AC, battery, UPS */
constexpr unsigned long kWakeOnLan = 4ul; /* kPMEthernetWakeOnLANSettings */

using GetAggressivenessFn = IOReturn (*)(IOService *self, unsigned long type, unsigned long *value);

MmioRegion g_notes[2];
uint8_t g_mac[6];
bool g_ready = false;
bool g_sleep_enabled = false;
bool g_feature_published = false;
eth_sleep::PhySession g_phy_sleep{};

struct PhyOps {
    bool online() const noexcept { return eth::is_online(); }
    bool raw_active() const noexcept { return eth::raw_active(); }
    bool wake_for_network() const noexcept { return wake_for_network_enabled(); }
    int phy_read(uint32_t reg) const noexcept { return eth::phy_read(reg); }
    bool phy_write(uint32_t reg, uint16_t val) const noexcept { return eth::phy_write(reg, val); }
};

volatile uint32_t *words(const MmioRegion &note) noexcept {
    return reinterpret_cast<volatile uint32_t *>(note.raw());
}

bool read_switch(IOReturn &result, unsigned long &value) noexcept {
    IOService *root = kpi_IOService_getPMRootDomain();
    if (!root) return false;
    value = 0;
    auto *vt = *reinterpret_cast<uint64_t **>(root);
    result = reinterpret_cast<GetAggressivenessFn>(vt[kpi::kSlotGetAggressiveness])(root, kWakeOnLan, &value);
    return true;
}

} // namespace

void publish_feature() noexcept {
    if (__atomic_exchange_n(&g_feature_published, true, __ATOMIC_ACQ_REL)) return;
    if (IOService *root = kpi_IOService_getPMRootDomain()) {
        kpi_IOPMrootDomain_publishFeature(root, kFeature, kOnAnyPower, nullptr);
    } else {
        __atomic_store_n(&g_feature_published, false, __ATOMIC_RELEASE);
    }
}

void on_sleep_enabled() noexcept {
    __atomic_store_n(&g_sleep_enabled, true, __ATOMIC_RELEASE);
    if (should_publish_for_sleep(true, eth::is_online())) publish_feature();
}

void on_ethernet_online() noexcept {
    if (should_publish_for_sleep(__atomic_load_n(&g_sleep_enabled, __ATOMIC_ACQUIRE), eth::is_online())) {
        publish_feature();
    }
}

bool wake_for_network_enabled() noexcept {
    IOReturn result = 0;
    unsigned long value = 0;
    return read_switch(result, value) && wake_for_network_on(result, value);
}

void eth_phy_will_sleep() noexcept {
    PhyOps ops{};
    if (g_phy_sleep.will_sleep(ops) == eth_sleep::Outcome::PoweredDown)
        klog("[malum:sleep] eth phy power-down\n");
}

void eth_phy_did_wake() noexcept {
    PhyOps ops{};
    const auto out = g_phy_sleep.did_wake(ops);
    if (out == eth_sleep::Outcome::Woke)
        klog("[malum:sleep] eth phy wake\n");
    else if (out == eth_sleep::Outcome::Failed)
        klog("[malum:sleep] eth phy wake failed\n");
}

void prepare() noexcept {
    if (!wanted(kpi_PE_boot_args(), bootdev::firmware_cmdline())) return;
    if (!eth::board_mac(g_mac) || !wol_mac_ok(g_mac)) {
        klog("[malum:wol] off: this Pi's Ethernet address isn't known\n");
        return;
    }
    if (!g_notes[0].map(WOL_NOTE_PA, WOL_NOTE_WORDS * 4u) ||
        !g_notes[1].map(WOL_NOTE_COPY_PA, WOL_NOTE_WORDS * 4u)) {
        klog("[malum:wol] off: no mapping for the note\n");
        return;
    }
    g_ready = true;
    /* Without a driver that can do it, powerd reports the switch as off. */
    publish_feature();
    klog("[malum:wol] on: after a shutdown the Pi listens for a magic packet\n");
}

void look_at_switch() noexcept {
    if (!g_ready) return;
    IOReturn result = 0;
    unsigned long value = 0;
    if (!read_switch(result, value)) return;
    if (switched_off(result, value)) {
        g_ready = false;
        klog("[malum:wol] \"Wake for network access\" is off: turning the Pi off\n");
    } else {
        klog("[malum:wol] \"Wake for network access\": %lu (0x%x)\n", value, static_cast<uint32_t>(result));
    }
}

void before_power_off() noexcept {
    if (!g_ready) return;
    klog("[malum:wol] restarting to listen for a magic packet\n");
    for (const MmioRegion &note : g_notes)
        wol_note_write(words(note), g_mac);
    register uint64_t x0 __asm__("x0") = kPsciSystemReset;
    __asm__ volatile("dsb sy\nhvc #0" : "+r"(x0) : : "x1", "x2", "x3", "memory");
    for (const MmioRegion &note : g_notes)
        wol_note_erase(words(note));
    klog("[malum:wol] the firmware didn't restart the Pi, turning it off\n");
}

} // namespace malum::wol
