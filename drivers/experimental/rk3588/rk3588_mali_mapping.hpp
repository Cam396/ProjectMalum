// SPDX-License-Identifier: MIT
#pragma once

#include "rk3588_graphics_kpi.hpp"

namespace malum::rk3588_mali {

/* Firmware reload and CSF recovery reuse these mappings for the lifetime of the GPU. */
struct PhysMapping {
    IOMemoryMap *map = nullptr;
    uint8_t *va = nullptr;
    uint64_t pa = 0;

    bool init(uint64_t phys, uint32_t bytes) noexcept {
        constexpr uint32_t kIOMapWriteThruCache = 0x00000200u;
        if (map) return false;
        auto *md = kpi_IOMemoryDescriptor_withPhysicalAddress(phys, bytes, kIODirectionInOut);
        if (!md) return false;
        map = kpi_IOMemoryDescriptor_map(md, kIOMapWriteThruCache);
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(md)); // retained by the map
        if (!map) return false;
        va = reinterpret_cast<uint8_t *>(kpi_IOMemoryMap_getVirtualAddress(map));
        if (!va) {
            release();
            return false;
        }
        pa = phys;
        return true;
    }

    void release() noexcept {
        if (map) kpi_OSObject_release(reinterpret_cast<const OSObject *>(map));
        *this = {};
    }
};

} // namespace malum::rk3588_mali
