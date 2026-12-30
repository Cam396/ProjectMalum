// SPDX-License-Identifier: MIT
/* Keep the PCI bridge and RP1 USB controllers powered during sleep so a keyboard or mouse can wake
 * the Pi. Ported from Pectin 2eafac81b (github.com/Cosmo/pectin, MIT, Copyright (c) 2026 pectin
 * contributors). */
#pragma once

#include "vma2_kpi.hpp"

namespace malum::apple_usb {

/* A service follows the combined output power of all its power parents
 * (IOService::handlePowerDomainWillChangeTo). IOPCIBridge, its devices and every USB service below
 * request kIOPMPowerOn. Adding a second power parent whose active state requires no input power
 * (inputPowerRequirement = 0) and always offers kIOPMPowerOn keeps macOS from powering them down. */
class StaysOn {
    static constexpr uint32_t kInstanceBytes = 0x180u;
    static constexpr uint64_t kIOPMPowerStateVersion1 = 1u;
    static constexpr uint64_t kIOPMPowerOn = 2u;
    static constexpr uint64_t kIOPMDeviceUsable = 0x8000u;

    static inline CustomMetaClass g_meta{};
    static inline uint64_t *g_vptr = nullptr;

    static bool define() noexcept {
        if (g_vptr) return true;
        if (kpi_OSMetaClass_getClassSize(&kpi_gMetaClass_IOService) > kInstanceBytes) return false;
        void *module = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
        if (!module) return false;
        const bool named = g_meta.init("MalumUSBPower", &kpi_gMetaClass_IOService, kInstanceBytes,
                                       [](const OSMetaClass *) -> OSObject * { return nullptr; });
        if (kpi_OSMetaClass_postModLoad(module) != 0 || !named) return false;
        uint64_t *methods = clone_vtable(kpi_vtable_IOService, kpi::kVtableSlotsIOService);
        if (!methods) return false;
        const auto keep = +[](void *) noexcept {};
        set_vslot(methods, kpi::kSlotDtorD1, keep);
        set_vslot(methods, kpi::kSlotDtorD0, keep);
        set_vslot(
            methods, kpi::kSlotGetMetaClass,
            +[](const void *) noexcept -> const OSMetaClass * { return g_meta.as_meta(); });
        g_vptr = methods;
        return true;
    }

    static IOService *create() noexcept {
        if (!g_vptr) return nullptr;
        auto *object = static_cast<IOService *>(kpi_IOMallocData(kInstanceBytes));
        if (!object) return nullptr;
        mem_zero(object, kInstanceBytes);
        kpi_IOService_ctor(object, g_meta.as_meta());
        install_vptr(object, g_vptr);
        kpi_OSMetaClass_instanceConstructed(g_meta.as_meta());
        return object;
    }

    static bool join_power_plane(IOService *service) noexcept {
        IOService *root = kpi_IOService_getPMRootDomain();
        if (!service || !root) return false;
        /* State 1 needs no power from its parent (inputPowerRequirement = 0), so it stays on
         * while IOPMrootDomain drops power for sleep. */
        IOPMPowerState states[2] = {
            {kIOPMPowerStateVersion1, 0u, 0u, 0u, 0u, 0u, 0u, 0u, {0u, 0u, 0u, 0u}},
            {kIOPMPowerStateVersion1,
             kIOPMDeviceUsable | kIOPMPowerOn,
             kIOPMPowerOn,
             0u,
             0u,
             0u,
             0u,
             0u,
             {0u, 0u, 0u, 0u}},
        };
        kpi_IOService_PMinit(service);
        if (kpi_IOService_addPowerChild(root, service) != kIOReturnSuccess) return false;
        if (kpi_IOService_registerPowerDriver(service, service, states, 2u) != kIOReturnSuccess) return false;
        kpi_IOService_makeUsable(service);
        return true;
    }

  public:
    /* The provider of a USB controller's IOPCIDevice is IOPCIBridge. */
    static bool keep(IOService *pci_device) noexcept {
        if (!pci_device) return false;
        IOService *bridge = kpi_IOService_getProvider(pci_device);
        IOService *resources = kpi_IOService_getResourceService();
        if (!bridge ||
            !kpi_OSMetaClassBase_metaCast(reinterpret_cast<const OSObject *>(bridge), "IOPCIBridge") ||
            !resources || !define())
            return false;
        IOService *node = create();
        if (!node) return false;
        if (!kpi_IOService_init(node, nullptr)) {
            kpi_OSObject_release(reinterpret_cast<const OSObject *>(node));
            return false;
        }
        kpi_IORegistryEntry_setName(node, "MalumUSBPower", nullptr);
        if (!kpi_IOService_attach(node, resources)) {
            kpi_OSObject_release(reinterpret_cast<const OSObject *>(node));
            return false;
        }
        if (!kpi_IOService_start(node, resources) || !join_power_plane(node) ||
            kpi_IOService_addPowerChild(node, bridge) != kIOReturnSuccess) {
            kpi_IOService_detach(node, resources);
            kpi_OSObject_release(reinterpret_cast<const OSObject *>(node));
            return false;
        }
        return true;
    }
};

} // namespace malum::apple_usb
