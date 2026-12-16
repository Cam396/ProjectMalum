/*
 * Host test driver for malum-kext/malum_pi5_entry.cpp (boot disk search & startup ordering).
 *
 * Compiled with -DMALUM_HOST_TEST and linked with malum_pi5_entry.cpp directly.
 * Verifies:
 *   1. No-op pass-through when ravyn_pi5 is absent or 0
 *   2. Exact bring-up stage ordering (bootdev -> aes -> mbox -> sysinfo -> nvstore -> storage)
 *   3. Single bring-up across IOFindBSDRoot retries
 *   4. verify_root() + conditional publish_boot_uuid() only on status == 0
 *   5. root_device_resolved() dispatched to USB, SDHCI, and NVMe
 */

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "aes_accel.hpp"
#include "apple_usb.hpp"
#include "bluetooth_cyw43455.hpp"
#include "boot_device.hpp"
#include "display_bcm2712.hpp"
#include "eth_rp1_macb.hpp"
#include "hdmi_audio_bcm2712.hpp"
#include "header_rp1.hpp"
#include "led_bcm2712.hpp"
#include "malum_v3d_service.hpp"
#include "nvme_bcm2712.hpp"
#include "nvstore_ean.hpp"
#include "pwrbtn_bcm2712.hpp"
#include "rtc_bcm2712.hpp"
#include "sdhci_bcm2712.hpp"
#include "smc_pi5.hpp"
#include "status_bcm2712.hpp"
#include "sysinfo_pi5.hpp"
#include "usb_storage_rp1.hpp"
#include "v3d71_hw.hpp"
#include "vc_mailbox.hpp"
#include "vma2_kpi.hpp"
#include "wifi_bcm43455.hpp"
#include "wifi_native.hpp"
#include "xhci_rp1.hpp"

extern "C" int ravyn_pi5_before_find_bsd_root(char *rootName, unsigned int rootNameSize, uint32_t *rootDev,
                                              uint32_t *flags);

namespace {

int g_ravyn_pi5 = 0;
int g_find_root_rc = 0;
const char *g_find_root_name = "disk2s1";
std::vector<std::string> g_events;
uint64_t g_verified_root_id = 0;
std::string g_verified_root_name;
uint64_t g_published_boot_uuid_id = 0;
int g_publish_boot_uuid_calls = 0;
int g_usb_resolved_calls = 0;
int g_sd_resolved_calls = 0;
int g_nvme_resolved_calls = 0;
int g_bringup_calls = 0;

void record(const char *ev) { g_events.emplace_back(ev); }

int index_of(const char *ev) {
    for (size_t i = 0; i < g_events.size(); ++i) {
        if (g_events[i] == ev) return static_cast<int>(i);
    }
    return -1;
}

}  // namespace

extern "C" {

void ravyn_darwin_iolog_tramp(const char *, const uint64_t *, size_t) {}

int kpi_PE_parse_boot_argn(const char *name, void *out, int max_len) {
    if (name && std::strcmp(name, "ravyn_pi5") == 0 && max_len >= 4) {
        if (g_ravyn_pi5 < 0) return 0;
        std::memcpy(out, &g_ravyn_pi5, 4);
        return 1;
    }
    return 0;
}

void kpi_IODelay(uint32_t) {}
ravyn::OSDictionary *kpi_IOService_serviceMatching(const char *, ravyn::OSDictionary *) { return nullptr; }
ravyn::IOService *kpi_IOService_copyMatchingService(ravyn::OSDictionary *) { return nullptr; }
void kpi_OSObject_release(const ravyn::OSObject *) {}
bool kpi_IORegistryEntry_setPropStr(void *, const char *, const char *) { return true; }

int kpi_IOFindBSDRoot(char *rootName, unsigned int rootNameSize, uint32_t *rootDev, uint32_t *flags) {
    record("IOFindBSDRoot");
    if (rootName && rootNameSize && g_find_root_name) {
        std::strncpy(rootName, g_find_root_name, rootNameSize - 1);
        rootName[rootNameSize - 1] = '\0';
    }
    if (rootDev) *rootDev = 0x01000002u;
    if (flags) *flags = 0u;
    return g_find_root_rc;
}

}  // extern "C"

namespace ravyn::bootdev {
void init() noexcept {
    ++g_bringup_calls;
    record("bootdev::init");
}
uint64_t root_resolved(const char *name) noexcept {
    record("bootdev::root_resolved");
    if (!name || !name[0]) return 0ULL;
    if (std::strcmp(name, "disk2s1") == 0) return 0x100000201ULL;
    if (std::strcmp(name, "disk3s5") == 0) return 0x100000305ULL;
    uint64_t h = 0x100000000ULL;
    for (const char *p = name; *p; ++p) h = (h * 33ULL) ^ static_cast<uint8_t>(*p);
    return h ? h : 1ULL;
}
void publish_boot_uuid(uint64_t id) noexcept {
    ++g_publish_boot_uuid_calls;
    g_published_boot_uuid_id = id;
    record("bootdev::publish_boot_uuid");
}
}  // namespace ravyn::bootdev

namespace ravyn::aes {
bool register_service() noexcept {
    record("aes::register_service");
    return true;
}
}  // namespace ravyn::aes

namespace ravyn::mbox {
bool init() noexcept {
    record("mbox::init");
    return true;
}
bool get_board_serial(char (&out)[17]) noexcept {
    std::strcpy(out, "0000000012345678");
    return true;
}
}  // namespace ravyn::mbox

namespace ravyn::sysinfo {
void publish() noexcept { record("sysinfo::publish"); }
}  // namespace ravyn::sysinfo

namespace ravyn::nvstore {
void init() noexcept { record("nvstore::init"); }
void verify_root(uint64_t root_id, const char *root_name) noexcept {
    g_verified_root_id = root_id;
    g_verified_root_name = root_name ? root_name : "";
    record("nvstore::verify_root");
}
}  // namespace ravyn::nvstore

namespace ravyn::rtc {
bool register_rtc() noexcept { return true; }
}
namespace ravyn::sdhci {
bool register_service() noexcept {
    record("sdhci::register_service");
    return true;
}
void root_device_resolved() noexcept { ++g_sd_resolved_calls; }
}  // namespace ravyn::sdhci
namespace ravyn::led {
bool init() noexcept { return true; }
}
namespace ravyn::nvme {
bool register_nvme() noexcept {
    record("nvme::register_nvme");
    return true;
}
void root_device_resolved() noexcept { ++g_nvme_resolved_calls; }
}  // namespace ravyn::nvme
namespace ravyn::v3d {
bool init() noexcept { return true; }
}
namespace ravyn::v3d_svc {
bool register_service() noexcept { return true; }
}
namespace ravyn::display {
bool register_display() noexcept { return true; }
}
namespace ravyn::eth {
bool register_ethernet() noexcept { return true; }
}
namespace ravyn::fan {
bool init() noexcept { return true; }
}
namespace ravyn::apple_usb {
bool selected() noexcept { return false; }
}
namespace ravyn::xhci {
bool register_usb() noexcept {
    record("xhci::register_usb");
    return true;
}
}  // namespace ravyn::xhci
namespace ravyn::usb_stor {
void root_device_resolved() noexcept { ++g_usb_resolved_calls; }
}
namespace ravyn::wifi_native {
bool selected() noexcept { return false; }
bool register_wifi() noexcept { return true; }
}  // namespace ravyn::wifi_native
namespace ravyn::wifi {
bool register_wifi() noexcept { return true; }
}
namespace ravyn::bt {
bool enabled() noexcept { return false; }
bool register_bluetooth() noexcept { return true; }
}  // namespace ravyn::bt
namespace ravyn::pwrbtn {
bool register_power_button() noexcept { return true; }
}
namespace ravyn::smc {
bool start() noexcept { return true; }
}
namespace ravyn::header {
bool start() noexcept { return true; }
}
namespace ravyn::hdmi_audio {
bool enabled() noexcept { return false; }
bool register_device() noexcept { return true; }
}  // namespace ravyn::hdmi_audio
namespace ravyn::status {
bool publish(const Stages &) noexcept { return true; }
}

int main(int argc, char **argv) {
    if (argc < 2) return 2;
    const std::string mode = argv[1];
    char root_name[64] = {};
    uint32_t root_dev = 0;
    uint32_t flags = 0;

    if (mode == "disabled") {
        g_ravyn_pi5 = 0;
        g_find_root_rc = 0;
        int rc = ravyn_pi5_before_find_bsd_root(root_name, sizeof(root_name), &root_dev, &flags);
        assert(rc == 0);
        assert(g_bringup_calls == 0);
        assert(g_events.size() == 1 && g_events[0] == "IOFindBSDRoot");
        assert(g_usb_resolved_calls == 0 && g_sd_resolved_calls == 0 && g_nvme_resolved_calls == 0);
    } else if (mode == "ordering_and_retry") {
        g_ravyn_pi5 = 1;
        /* First attempt fails (e.g. root disk still enumerating) */
        g_find_root_rc = -1;
        g_find_root_name = "disk2s1";
        int rc1 = ravyn_pi5_before_find_bsd_root(root_name, sizeof(root_name), &root_dev, &flags);
        assert(rc1 == -1);
        assert(g_bringup_calls == 1);
        assert(index_of("bootdev::init") < index_of("aes::register_service"));
        assert(index_of("aes::register_service") < index_of("mbox::init"));
        assert(index_of("mbox::init") < index_of("sysinfo::publish"));
        assert(index_of("sysinfo::publish") < index_of("nvstore::init"));
        assert(index_of("nvstore::init") < index_of("sdhci::register_service"));
        assert(index_of("nvstore::init") < index_of("nvme::register_nvme"));
        assert(index_of("nvstore::init") < index_of("xhci::register_usb"));
        assert(index_of("xhci::register_usb") < index_of("IOFindBSDRoot"));
        assert(index_of("IOFindBSDRoot") < index_of("bootdev::root_resolved"));
        assert(index_of("bootdev::root_resolved") < index_of("nvstore::verify_root"));
        assert(g_verified_root_id == 0x100000201ULL);
        assert(g_verified_root_name == "disk2s1");
        assert(g_publish_boot_uuid_calls == 0); /* not published while status != 0 */
        assert(g_usb_resolved_calls == 1 && g_sd_resolved_calls == 1 && g_nvme_resolved_calls == 1);

        /* Second attempt succeeds: bring-up must NOT re-run, boot-uuid MUST publish */
        g_find_root_rc = 0;
        g_find_root_name = "disk3s5";
        int rc2 = ravyn_pi5_before_find_bsd_root(root_name, sizeof(root_name), &root_dev, &flags);
        assert(rc2 == 0);
        assert(g_bringup_calls == 1);
        assert(g_verified_root_name == "disk3s5");
        assert(g_publish_boot_uuid_calls == 1);
        assert(g_verified_root_id == 0x100000305ULL);
        assert(g_published_boot_uuid_id == 0x100000305ULL);
        assert(g_usb_resolved_calls == 2 && g_sd_resolved_calls == 2 && g_nvme_resolved_calls == 2);
    } else {
        std::fprintf(stderr, "unknown mode: %s\n", argv[1]);
        return 2;
    }
    return 0;
}
