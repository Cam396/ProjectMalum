/* Clean-room Raspberry Pi 5 (BCM2712) HDMI Framebuffer bring-up for macOS 27.2.1 (vma2).
 *
 * Queries XNU's live console video descriptor (populated from BCM2712 VideoCore Property
 * Mailbox by Stage-1) and attaches Apple's built-in IOBootFramebuffer + IOFramebuffer
 * hierarchy to IODisplayWrangler so CoreGraphics / WindowServer / SkyLight can open
 * the live HDMI display natively.
 */

#include "display_bcm2712.hpp"
#include "vc_mailbox.hpp"
#include "vma2_kpi.hpp"

namespace ravyn::display {

namespace {

inline constexpr uint32_t kProvInstanceSize = 0x180u;

CustomMetaClass g_prov_meta{};
uint64_t *g_prov_vptr = nullptr;
void *g_prov_instance = nullptr;
IOService *g_boot_fb = nullptr;
FramebufferDesc g_fb{};
IOMemoryDescriptor *g_fb_md = nullptr;

const OSMetaClass *prov_getMetaClass(const void *) noexcept { return g_prov_meta.as_meta(); }
OSObject *prov_alloc(const OSMetaClass *) noexcept { return nullptr; }
void prov_dtor_noop(void *) noexcept {}

template <typename Ret, typename... Args>
inline Ret vcall(void *obj, uint32_t slot, Args... args) noexcept {
    auto *vt = *reinterpret_cast<uint64_t **>(obj);
    using Fn = Ret (*)(void *, Args...);
    return reinterpret_cast<Fn>(vt[slot])(obj, args...);
}

}  // namespace

bool register_display() noexcept {
    if (g_boot_fb) return true;

    IOService *platform = kpi_IOService_getPlatform();
    if (!platform) {
        klog("[RAVYN-DISP] IOService::getPlatform() returned null\n");
        return false;
    }

    PE_Video vid{};
    const IOReturn kr = kpi_IOPlatformExpert_getConsoleInfo(platform, &vid);
    mbox::FramebufferInfo fbi{};
    if (mbox::alloc_framebuffer(1024u, 768u, 32u, fbi)) {
        mem_zero(&vid, sizeof(vid));
        vid.v_baseAddr = static_cast<unsigned long>(fbi.phys_addr);
        vid.v_rowBytes = static_cast<unsigned long>(fbi.pitch);
        vid.v_width    = static_cast<unsigned long>(fbi.width);
        vid.v_height   = static_cast<unsigned long>(fbi.height);
        vid.v_depth    = static_cast<unsigned long>(fbi.depth);
        vid.v_display  = 1ul; /* kPEGraphicsMode */
        vid.v_length   = static_cast<unsigned long>(fbi.size);
        kpi_IOPlatformExpert_setConsoleInfo(platform, &vid, 1u);
        klog("[RAVYN-DISP] VideoCore HDMI FB allocated: pa=0x%llx %ux%u stride=%u bpp=%u sz=%u\n",
             static_cast<unsigned long long>(fbi.phys_addr), fbi.width, fbi.height,
             fbi.pitch, fbi.depth, fbi.size);
    } else if (kr == kIOReturnSuccess && vid.v_baseAddr != 0ul && vid.v_width != 0ul && vid.v_height != 0ul) {
        klog("[RAVYN-DISP] Headless fallback FB active: pa=0x%lx %lux%lu stride=%lu depth=%lu\n",
             vid.v_baseAddr, vid.v_width, vid.v_height, vid.v_rowBytes, vid.v_depth);
    } else {
        klog("[RAVYN-DISP] No VideoCore HDMI or fallback framebuffer available\n");
        return false;
    }

    void *mod = kpi_OSMetaClass_preModLoad("com.apple.driver.FairPlayIOKit");
    if (!g_prov_meta.init("RavynPi5Display", &kpi_gMetaClass_IOService, kProvInstanceSize, prov_alloc)) {
        if (mod) kpi_OSMetaClass_postModLoad(mod);
        klog("[RAVYN-DISP] failed to init RavynPi5Display OSMetaClass\n");
        return false;
    }
    if (mod) kpi_OSMetaClass_postModLoad(mod);

    g_prov_vptr = clone_vtable(kpi_vtable_IOService, kpi::kVtableSlotsIOService);
    g_prov_instance = kpi_IOMallocData(kProvInstanceSize);
    if (!g_prov_vptr || !g_prov_instance) return false;

    mem_zero(g_prov_instance, kProvInstanceSize);
    set_vslot(g_prov_vptr, kpi::kSlotDtorD1, prov_dtor_noop);
    set_vslot(g_prov_vptr, kpi::kSlotDtorD0, prov_dtor_noop);
    set_vslot(g_prov_vptr, kpi::kSlotGetMetaClass, prov_getMetaClass);

    auto *prov = static_cast<IOService *>(g_prov_instance);
    kpi_IOService_ctor(prov, g_prov_meta.as_meta());
    install_vptr(prov, g_prov_vptr);
    kpi_OSMetaClass_instanceConstructed(g_prov_meta.as_meta());

    if (!kpi_IOService_init(prov, nullptr)) return false;
    kpi_IORegistryEntry_setName(prov, "RavynPi5Display", nullptr);
    kpi_IORegistryEntry_setPropStr(prov, "IOClass", "RavynPi5Display");
    kpi_IORegistryEntry_setPropStr(prov, "device_type", "display");
    kpi_IORegistryEntry_setPropU64(prov, "AAPL,boot-display", 1ULL, 32u);
    kpi_IORegistryEntry_setPropU64(prov, "width", vid.v_width, 32u);
    kpi_IORegistryEntry_setPropU64(prov, "height", vid.v_height, 32u);
    kpi_IORegistryEntry_setPropU64(prov, "stride", vid.v_rowBytes, 32u);

    IOService *resources = kpi_IOService_getResourceService();
    if (!resources || !kpi_IOService_attach(prov, resources)) return false;
    kpi_IOService_start(prov, resources);
    kpi_IOService_registerService(prov, 0u);

    IOService *fb = kpi_IOBootFramebuffer_alloc(&kpi_gMetaClass_IOBootFramebuffer);
    if (!fb) {
        klog("[RAVYN-DISP] IOBootFramebuffer::alloc failed\n");
        return false;
    }
    if (!kpi_IOService_init(fb, nullptr)) {
        klog("[RAVYN-DISP] IOBootFramebuffer::init failed\n");
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(fb));
        return false;
    }
    if (!kpi_IOService_attach(fb, prov)) {
        klog("[RAVYN-DISP] IOBootFramebuffer::attach failed\n");
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(fb));
        return false;
    }

    int32_t score = 0;
    IOService *probed = kpi_IOBootFramebuffer_probe(fb, prov, &score);
    if (!probed) {
        klog("[RAVYN-DISP] IOBootFramebuffer::probe declined (score=%d)\n", score);
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(fb));
        return false;
    }

    if (!vcall<bool>(fb, kpi::kSlotStart, prov)) {
        klog("[RAVYN-DISP] IOBootFramebuffer::start failed\n");
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(fb));
        return false;
    }

    kpi_IOService_registerService(fb, 0u);
    g_boot_fb = fb;
    g_fb.phys_addr = static_cast<uint64_t>(vid.v_baseAddr);
    g_fb.width     = static_cast<uint32_t>(vid.v_width);
    g_fb.height    = static_cast<uint32_t>(vid.v_height);
    g_fb.stride    = static_cast<uint32_t>(vid.v_rowBytes);
    g_fb.size      = static_cast<uint32_t>(vid.v_length ? vid.v_length : (vid.v_rowBytes * vid.v_height));
    g_fb_md        = kpi_IOMemoryDescriptor_withPhysicalAddress(g_fb.phys_addr, g_fb.size, kIODirectionInOut);
    klog("[RAVYN-DISP] ONLINE! IOBootFramebuffer attached to %lux%lu HDMI/fallback FB @ 0x%llx!\n",
         vid.v_width, vid.v_height, static_cast<unsigned long long>(g_fb.phys_addr));
    return true;
}

const FramebufferDesc &active_fb() noexcept { return g_fb; }

IOMemoryDescriptor *retain_fb_memory() noexcept {
    if (!g_fb_md) return nullptr;
    kpi_OSObject_retain(reinterpret_cast<const OSObject *>(g_fb_md));
    return g_fb_md;
}

}  // namespace ravyn::display
