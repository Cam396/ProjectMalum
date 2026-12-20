// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Project Malum contributors
/* IOAudioFamily device and engine for BCM2712 HDMI audio (spec section 13), built on the
 * KPI bindings and vtable slot constants from include/vma2_kpi.hpp and
 * include/vma2_kpi_slots.hpp. Hardware side lives in hdmi_audio_hw.cpp. */

#include <stddef.h>
#include <stdint.h>

#include "hdmi_audio_bcm2712.hpp"
#include "hdmi_audio_calc.hpp"
#include "hdmi_audio_internal.hpp"
#include "malum_platform.hpp"
#include "vma2_kpi.hpp"

namespace ravyn::hdmi_audio {

/* FDT-verified HDMI controller compatible string for the IORegistry "compatible" property
 * and the IOAudioDevice model name (spec 13.1); set by engine_register_device(). */
const char *g_compat_str = nullptr;

namespace {

/* ------------------------------------------------------------------ */
/* Section 13.2: Darwin ARM64 XNU struct layouts (ABI-matched copies;   */
/* the KPI layer only forward-declares these opaque structs).           */
/* ------------------------------------------------------------------ */

struct audio_sample_rate {
    uint32_t whole_hz; /* offset 0: whole Hz */
    uint32_t fraction; /* offset 4: fractional part */
};

struct audio_stream_format {
    uint32_t channel_count;          /* offset 0 */
    uint32_t sample_format;          /* offset 4: 'lpcm' */
    uint32_t numeric_representation; /* offset 8: 'sint' */
    uint8_t bit_depth;               /* offset 12 */
    uint8_t bit_width;               /* offset 13 */
    uint8_t alignment;               /* offset 14: low-aligned */
    uint8_t byte_order;              /* offset 15: little-endian */
    uint8_t is_mixable;              /* offset 16 */
    uint8_t padding[3];              /* offsets 17-19 */
    uint32_t driver_tag;             /* offset 20 */
};

inline constexpr uint32_t kLpcmFourCc = 0x6C70636Du;          /* 'lpcm' (spec 13.1) */
inline constexpr uint32_t kSintFourCc = 0x73696E74u;          /* 'sint' (spec 13.1) */
inline constexpr uint32_t kHdmiTransportFourCc = 0x68646D69u; /* 'hdmi' (spec 13.1) */

/* The single supported stream format: 2 channels, 16-bit signed little-endian LPCM
 * (spec 13.1). */
inline constexpr audio_stream_format kStereoFormat = {
    /* channel_count */ 2u,
    /* sample_format */ kLpcmFourCc,
    /* numeric_representation */ kSintFourCc,
    /* bit_depth */ 16u,
    /* bit_width */ 16u,
    /* alignment */ 1u,
    /* byte_order */ 1u,
    /* is_mixable */ 1u,
    /* padding */ {0u, 0u, 0u},
    /* driver_tag */ 0u,
};

bool formats_match(const audio_stream_format &a, const audio_stream_format &b) noexcept {
    return a.channel_count == b.channel_count && a.sample_format == b.sample_format &&
           a.numeric_representation == b.numeric_representation && a.bit_depth == b.bit_depth &&
           a.bit_width == b.bit_width && a.alignment == b.alignment && a.byte_order == b.byte_order &&
           a.is_mixable == b.is_mixable && a.driver_tag == b.driver_tag;
}

/* ------------------------------------------------------------------ */
/* Engine control block. IOAudioEngine instances are fixed-size (0x118  */
/* bytes, spec 2.3), so driver state lives in a separate allocation.    */
/* Driver-persistent: allocated once by engine_register_device() and    */
/* never freed, so it stays valid on every failure path (spec 3.5).     */
/* ------------------------------------------------------------------ */

struct engine_state {
    void *device_obj = nullptr;                   /* the IOAudioDevice instance */
    void *engine_obj = nullptr;                   /* the IOAudioEngine instance */
    IOBufferMemoryDescriptor *pcm_desc = nullptr; /* CoreAudio PCM buffer descriptor */
    void *pcm_va = nullptr;                       /* PCM buffer virtual address */
    IOAudioStream *stream = nullptr;              /* the single output IOAudioStream */
    uint32_t sample_rate_hz = 48000u;             /* configured sample rate */
    IOTimerEventSource *timer = nullptr;          /* watchdog timer event source */
    bool timer_armed = false;
    bool active = false;             /* atomic: stream actively running */
    bool post_fault_restart = false; /* watchdog faulted while clients remained (13.6) */
    uint32_t last_polled_frame = 0;
    uint32_t cached_frame = 0;    /* atomic: last frame index seen by the watchdog */
    uint32_t snap_sink_state = 0; /* sink state word captured at start (12.3) */
    uint64_t stall_mach = 0;      /* stall threshold in Mach absolute time */
    uint64_t last_progress_mach = 0;
};

engine_state *g_eng = nullptr;

/* Metaclass / vtable storage (spec 2.3). */
CustomMetaClass g_dev_meta = {};
CustomMetaClass g_eng_meta = {};
uint64_t *g_dev_vtable = nullptr;
uint64_t *g_eng_vtable = nullptr;

/* Section 2.3 step 3: factory callbacks return nullptr; the driver allocates instances
 * directly with kpi_IOMallocData(). */
OSObject *null_alloc_factory(const OSMetaClass *) noexcept {
    return nullptr;
}

engine_state *state_for(void *self) noexcept {
    if (!g_eng) return nullptr;
    if (self == g_eng->engine_obj || self == g_eng->device_obj) return g_eng;
    return nullptr;
}

uint8_t current_fs_code(const engine_state *es) noexcept {
    const calc::rate_info *ri = calc::find_rate(es->sample_rate_hz);
    return ri ? ri->iec_fs_code : 0x2u; /* 48 kHz fallback */
}

/* ------------------------------------------------------------------ */
/* Watchdog (spec 13.4).                                                */
/* ------------------------------------------------------------------ */

void fault_stop(engine_state *es, const char *reason) noexcept {
    __atomic_store_n(&es->active, false, __ATOMIC_RELEASE);
    es->post_fault_restart = true;
    hw_dump_transport(reason, es->last_polled_frame); /* spec 14.9 DMA/MAI dump */
    const int32_t rc = kpi_IOAudioEngine_stopAudioEngine(es->engine_obj);
    klog("[RAVYN-AUDIO] fault stop: stopAudioEngine returned 0x%x, engine state %u\n", rc,
         kpi_IOAudioEngine_getState(es->engine_obj));
}

void watchdog_tick(engine_state *es) noexcept {
    if (!__atomic_load_n(&es->active, __ATOMIC_ACQUIRE)) return;
    const uint64_t t_now = kpi_mach_absolute_time();

    /* Spec 13.4 step 3: link still ready, same sink generation, unchanged clock registers. */
    const bool link_ok = hw_link_ready() && hw_sink_state() == es->snap_sink_state;
    const bool clock_ok = hw_clocks_unchanged();
    if (link_ok && clock_ok) {
        uint32_t k = 0;
        if (hw_dma_frame_index(k) && k != es->last_polled_frame) {
            es->last_progress_mach = t_now;
            if (k < es->last_polled_frame) {
                /* Ring wrap: back-calculate the loop-wrap timestamp for IOAudioFamily /
                 * CoreAudio HAL clock tracking (spec 13.4 step 4). */
                const calc::rate_info *ri = calc::find_rate(es->sample_rate_hz);
                const uint64_t dt_ns = ri ? (static_cast<uint64_t>(k) * 1000000000ULL) / ri->hz : 0ULL;
                uint64_t dt_mach = 0;
                kpi_nanoseconds_to_absolutetime(dt_ns, &dt_mach);
                /* No const: takeTimeStamp's timestamp parameter is a non-const out-pointer
                 * the engine writes the loop timestamp back through. */
                uint64_t t_wrap = (t_now >= dt_mach) ? (t_now - dt_mach) : t_now;
                kpi_IOAudioEngine_takeTimeStamp(es->engine_obj, true, &t_wrap);
            }
            es->last_polled_frame = k;
            __atomic_store_n(&es->cached_frame, k, __ATOMIC_RELAXED);
        }
    } else {
        fault_stop(es, link_ok ? "clock changed under the running stream" : "link lost");
        return;
    }

    /* Spec 13.4 step 5: stall handling. */
    if ((t_now - es->last_progress_mach) >= es->stall_mach) {
        fault_stop(es, "DMA channel stalled past the stall threshold");
        return;
    }

    /* Spec 13.4 step 6: re-arm. */
    if (kpi_IOTimerEventSource_setTimeoutMS(es->timer, kWatchdogPollMs) != kIOReturnSuccess)
        fault_stop(es, "watchdog timer rearm failure");
}

void watchdog_trampoline(OSObject *owner, IOTimerEventSource *timer) noexcept {
    (void)owner;
    (void)timer;
    if (g_eng) watchdog_tick(g_eng);
}

void disarm_watchdog(engine_state *es) noexcept {
    if (!es->timer_armed || !es->timer) {
        es->timer_armed = false;
        return;
    }
    kpi_IOTimerEventSource_cancelTimeout(es->timer);
    es->timer_armed = false;
    if (IOWorkLoop *wl = kpi_IOAudioEngine_getWorkLoop(es->engine_obj))
        kpi_IOWorkLoop_removeEventSource(wl, reinterpret_cast<IOEventSource *>(es->timer));
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(es->timer));
    es->timer = nullptr;
}

/* ------------------------------------------------------------------ */
/* IOAudioDevice subclass vtable slots (spec 13.3).                     */
/* ------------------------------------------------------------------ */

void dev_dtor(void *self) noexcept {
    kpi_IOAudioDevice_dtor(self);
    kpi_IOFreeData(self, 0xe0u); /* macOS 27 ARM64 IOAudioDevice instance size (spec 2.3) */
}

const OSMetaClass *dev_get_meta(void *self) noexcept {
    (void)self;
    return g_dev_meta.as_meta();
}

bool dev_init_hardware(void *self, IOService *provider) noexcept {
    if (!kpi_IOAudioDevice_initHardware(self, provider)) return false;
    kpi_IOAudioDevice_setDeviceName(self, hw_sink_name());
    kpi_IOAudioDevice_setManufacturerName(self, "Broadcom");
    kpi_IOAudioDevice_setDeviceModelName(self, g_compat_str ? g_compat_str : "brcm,bcm2712-hdmi");
    kpi_IOAudioDevice_setDeviceTransportType(self, kHdmiTransportFourCc);

    /* Construct the IOAudioEngine subclass instance (spec 2.3 step 5). */
    void *engine = kpi_IOMallocData(0x118u);
    if (!engine) {
        klog("[RAVYN-AUDIO] engine construction failed: no memory for the 0x118-byte instance\n");
        return false;
    }
    mem_zero(engine, 0x118u);
    kpi_IOAudioEngine_ctor(engine, g_eng_meta.as_meta());
    install_vptr(engine, g_eng_vtable);
    kpi_OSMetaClass_instanceConstructed(g_eng_meta.as_meta());
    klog("[RAVYN-AUDIO] IOAudioEngine instance constructed\n");

    /* Spec 2.3 step 6 / 13.3 step 4: the mandatory init before the engine reaches any
     * other IOKit call. The C2 base ctor does not allocate the IORegistryEntry registry
     * table, leaving the pointer at offset 0x10 null; activateAudioEngine attaches the
     * engine via IOService::attach -> IORegistryEntry::attachToParent, which loads that
     * pointer and dereferences +0x8, so skipping init faults at FAR 0x8 (the round-4
     * panic). On failure: log, drop the creation reference, return false. */
    if (!kpi_IOAudioEngine_init(engine, nullptr)) {
        klog("[RAVYN-AUDIO] engine init failed: dropping the creation reference\n");
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(engine));
        return false;
    }

    /* Spec 13.3 step 5: make the engine's driver state reachable from the engine pointer
     * before activation; activateAudioEngine runs the engine's initHardware override
     * synchronously and its overrides resolve state through state_for(). */
    if (g_eng) {
        g_eng->engine_obj = engine;
        g_eng->device_obj = self;
    }

    /* Spec 13.3 steps 6-7: activate. Both outcomes drop the caller's creation reference:
     * on failure the release runs the engine's free and D0 slots; on success the device
     * has retained the engine and this drops the local reference. */
    const int32_t act =
        kpi_IOAudioDevice_activateAudioEngine(self, reinterpret_cast<IOAudioEngine *>(engine));
    kpi_OSObject_release(reinterpret_cast<const OSObject *>(engine));
    if (act != kIOReturnSuccess) {
        klog("[RAVYN-AUDIO] activateAudioEngine failed: 0x%x\n", act);
        return false;
    }
    return true;
}

/* ------------------------------------------------------------------ */
/* IOAudioEngine subclass vtable slots (spec 13.3).                     */
/* ------------------------------------------------------------------ */

void eng_dtor(void *self) noexcept {
    kpi_IOAudioEngine_dtor(self);
    kpi_IOFreeData(self, 0x118u); /* macOS 27 ARM64 IOAudioEngine instance size (spec 2.3) */
    /* Spec 3.5: the engine_state block is driver-persistent state and is deliberately NOT
     * freed here. An engine destroyed after a failed init or activateAudioEngine must not
     * free or invalidate shared driver state while engine_register_device()'s back-out or
     * teardown path still uses it; the block lives for the one-shot driver's lifetime. */
}

const OSMetaClass *eng_get_meta(void *self) noexcept {
    (void)self;
    return g_eng_meta.as_meta();
}

void eng_stop(void *self, IOService *provider) noexcept {
    engine_state *es = state_for(self);
    if (es) disarm_watchdog(es);
    kpi_IOAudioEngine_stop(self, provider);
}

void eng_free(void *self) noexcept {
    engine_state *es = state_for(self);
    if (es) disarm_watchdog(es);
    kpi_IOAudioEngine_free(self);
    /* Release the PCM buffer only AFTER IOAudioEngine_free, so IOAudioFamily releases the
     * IOAudioStream before its sample buffer disappears (spec 13.3). */
    if (es && es->pcm_desc) {
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(es->pcm_desc));
        es->pcm_desc = nullptr;
        es->pcm_va = nullptr;
    }
}

bool eng_init_hardware(void *self, IOService *provider) noexcept {
    engine_state *es = state_for(self);
    if (!es) return false;
    if (!kpi_IOAudioEngine_initHardware(self, provider)) return false;
    klog("[RAVYN-AUDIO] engine initHardware: rate %u Hz, buffer %u frames, offset %u frames\n",
         es->sample_rate_hz, kRingFrames, kSampleOffsetFrames);

    kpi_IOAudioEngine_setDescription(self, hw_sink_name());
    const audio_sample_rate rate = {es->sample_rate_hz, 0u};
    kpi_IOAudioEngine_setSampleRate(self, reinterpret_cast<const _IOAudioSampleRate *>(&rate));
    kpi_IOAudioEngine_setNumSampleFramesPerBuffer(self, kRingFrames);
    kpi_IOAudioEngine_setSampleOffset(self, kSampleOffsetFrames);

    /* Page-aligned PCM buffer: 12,288 frames * 2 channels * 2 bytes = 49,152 bytes
     * (3 x 16 KiB host pages, spec 13.1). */
    IOBufferMemoryDescriptor *buf =
        kpi_IOBufferMemoryDescriptor_withOptions(kIODirectionInOut, kRingFrames * 2u * 2u, kHostPageSize);
    if (!buf) {
        klog("[RAVYN-AUDIO] engine initHardware: PCM buffer allocation failed\n");
        return false;
    }
    es->pcm_desc = buf;
    es->pcm_va = kpi_IOBufferMemoryDescriptor_getBytesNoCopy(buf);
    if (!es->pcm_va) {
        klog("[RAVYN-AUDIO] engine initHardware: PCM buffer virtual address unavailable\n");
        return false;
    }
    mem_zero(es->pcm_va, kRingFrames * 2u * 2u);

    /* Output stream: direction 0, starting channel ID 1, name = sink name (spec 13.1). */
    IOAudioStream *stream = kpi_IOAudioStream_alloc(&kpi_gMetaClass_IOAudioStream);
    if (!stream) {
        klog("[RAVYN-AUDIO] engine initHardware: IOAudioStream allocation failed\n");
        return false;
    }
    es->stream = stream;
    if (!kpi_IOAudioStream_initWithAudioEngine(stream, reinterpret_cast<IOAudioEngine *>(self), 0u, 1u,
                                               hw_sink_name(), nullptr)) {
        klog("[RAVYN-AUDIO] engine initHardware: IOAudioStream init failed\n");
        return false;
    }
    kpi_IOAudioStream_setSampleBuffer(stream, es->pcm_va, kRingFrames * 2u * 2u);

    /* Advertise one available format entry per sink-supported sample rate (spec 13.1). */
    const uint32_t mask = hw_sink_rate_mask();
    uint32_t advertised = 0u;
    for (size_t i = 0; i < calc::kRateCount; ++i) {
        if ((mask >> calc::kRates[i].cta_bit) & 1u) {
            const audio_sample_rate lo = {calc::kRates[i].hz, 0u};
            const audio_sample_rate hi = {calc::kRates[i].hz, 0u};
            kpi_IOAudioStream_addAvailableFormat(
                stream, reinterpret_cast<const _IOAudioStreamFormat *>(&kStereoFormat),
                reinterpret_cast<const _IOAudioSampleRate *>(&lo),
                reinterpret_cast<const _IOAudioSampleRate *>(&hi), nullptr, 0u);
            ++advertised;
        }
    }
    /* Set the initial format without calling format-change callbacks (spec 13.1). */
    kpi_IOAudioStream_setFormat(stream, reinterpret_cast<const _IOAudioStreamFormat *>(&kStereoFormat),
                                false);

    if (kpi_IOAudioEngine_addAudioStream(self, stream) != kIOReturnSuccess) {
        klog("[RAVYN-AUDIO] engine initHardware: addAudioStream failed\n");
        return false;
    }
    klog("[RAVYN-AUDIO] IOAudioStream attached: %u rate entries, format 'lpcm'/'sint' 16-bit stereo\n",
         advertised);
    return true;
}

uint32_t eng_current_frame(void *self) noexcept {
    engine_state *es = state_for(self);
    if (!es) return 0u;
    uint32_t k = 0;
    if (__atomic_load_n(&es->active, __ATOMIC_ACQUIRE) && hw_dma_frame_index(k)) return k;
    return __atomic_load_n(&es->cached_frame, __ATOMIC_RELAXED);
}

bool eng_hi_res(void *self) noexcept {
    (void)self;
    return false; /* no high-resolution interval reporting (spec 13.3) */
}

int32_t eng_start_client(void *self, IOAudioEngineUserClient *client) noexcept {
    engine_state *es = state_for(self);
    if (es) {
        klog("[RAVYN-AUDIO] startClient: engine state %u, device power state %u, pending power state "
             "%u\n",
             kpi_IOAudioEngine_getState(self),
             es->device_obj ? kpi_IOAudioDevice_getPowerState(es->device_obj) : 0u,
             es->device_obj ? kpi_IOAudioDevice_getPendingPowerState(es->device_obj) : 0u);
    }
    const int32_t rc = kpi_IOAudioEngine_startClient(self, client);
    klog("[RAVYN-AUDIO] startClient: returned 0x%x\n", rc);
    return rc;
}

int32_t eng_increment_clients(void *self) noexcept {
    engine_state *es = state_for(self);
    if (!es) return kIOReturnError;
    /* Spec 13.6: after a watchdog fault while clients remain connected, IOAudioFamily will
     * not restart the engine unless the post-fault flag drives it here. */
    if (es->post_fault_restart && kpi_IOAudioEngine_getState(self) != 0u)
        return kOfflineReturn; /* 0xe00002d7 */
    const int32_t r = kpi_IOAudioEngine_incrementActiveUserClients(self);
    if (r == kIOReturnSuccess && es->post_fault_restart) {
        const int32_t r2 = kpi_IOAudioEngine_startAudioEngine(self);
        if (r2 != kIOReturnSuccess) {
            kpi_IOAudioEngine_decrementActiveUserClients(self); /* roll back */
            klog("[RAVYN-AUDIO] post-fault restart failed: 0x%x\n", r2);
            return r2;
        }
        es->post_fault_restart = false;
        klog("[RAVYN-AUDIO] post-fault restart succeeded\n");
    }
    return r;
}

int32_t eng_start_engine(void *self) noexcept {
    engine_state *es = state_for(self);
    if (!es) return kIOReturnError;
    if (es->timer_armed) return kIOReturnBusy; /* spec 13.4 step 1 */

    /* Spec 13.4 step 2: lazily create the watchdog timer on the engine work loop. */
    IOWorkLoop *wl = kpi_IOAudioEngine_getWorkLoop(self);
    if (!wl) {
        klog("[RAVYN-AUDIO] startEngine: no work loop on the engine\n");
        return kNoResourcesReturn; /* 0xe00002be kIOReturnNoResources */
    }
    IOTimerEventSource *timer =
        kpi_IOTimerEventSource_create(0xFFu /* kIOTimerEventSourceOptionsPriorityWorkLoop */,
                                      reinterpret_cast<OSObject *>(self), watchdog_trampoline);
    if (!timer) {
        klog("[RAVYN-AUDIO] startEngine: watchdog timer creation failed\n");
        return kIOReturnNoMemory;
    }
    es->timer = timer;
    es->timer_armed = true;
    if (kpi_IOWorkLoop_addEventSource(wl, reinterpret_cast<IOEventSource *>(timer)) != kIOReturnSuccess) {
        klog("[RAVYN-AUDIO] startEngine: failed to add the watchdog timer to the work loop\n");
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(timer));
        es->timer = nullptr;
        es->timer_armed = false;
        return kNoResourcesReturn;
    }

    /* Spec 13.4 step 3: reset frame tracking and zero the PCM buffer. */
    es->last_polled_frame = 0u;
    es->cached_frame = 0u;
    if (es->pcm_va) mem_zero(es->pcm_va, kRingFrames * 2u * 2u);

    /* Spec 13.4 step 4: start the hardware. On failure return 0xe00002d7 (kIOReturnOffline
     * per IOKit/IOReturn.h; note vma2_kpi.hpp's kIOReturnOffline alias is 0xe00002d9). */
    const int32_t hw_rc = hw_start_stream(es->sample_rate_hz);
    if (hw_rc != kIOReturnSuccess) {
        klog("[RAVYN-AUDIO] startEngine: hardware start failed: 0x%x\n", hw_rc);
        kpi_IOWorkLoop_removeEventSource(wl, reinterpret_cast<IOEventSource *>(timer));
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(timer));
        es->timer = nullptr;
        es->timer_armed = false;
        return kOfflineReturn;
    }

    /* Spec 13.4 step 5: initial loop-0 anchor timestamp. */
    kpi_IOAudioEngine_takeTimeStamp(self, false, nullptr);

    /* Spec 13.4 step 6: last-progress timestamp, stall threshold conversion, arm. */
    es->last_progress_mach = kpi_mach_absolute_time();
    kpi_nanoseconds_to_absolutetime(static_cast<uint64_t>(kWatchdogStallMs) * 1000000ULL, &es->stall_mach);
    es->snap_sink_state = hw_sink_state();
    if (kpi_IOTimerEventSource_setTimeoutMS(timer, kWatchdogPollMs) != kIOReturnSuccess) {
        klog("[RAVYN-AUDIO] startEngine: watchdog timer arm failure\n");
        hw_stop_stream();
        kpi_IOWorkLoop_removeEventSource(wl, reinterpret_cast<IOEventSource *>(timer));
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(timer));
        es->timer = nullptr;
        es->timer_armed = false;
        return kIOReturnError;
    }

    /* Spec 13.4 step 7: mark armed, clear post-fault restart, publish active state. */
    es->post_fault_restart = false;
    __atomic_store_n(&es->active, true, __ATOMIC_RELEASE);
    klog("[RAVYN-AUDIO] startEngine: stream active at %u Hz, watchdog poll %u ms, stall %u ms\n",
         es->sample_rate_hz, kWatchdogPollMs, kWatchdogStallMs);
    return kIOReturnSuccess;
}

int32_t eng_stop_engine(void *self) noexcept {
    engine_state *es = state_for(self);
    if (!es) return kIOReturnError;
    __atomic_store_n(&es->active, false, __ATOMIC_RELEASE); /* spec 13.4 step 1 */
    disarm_watchdog(es); /* cancel + remove from the work loop + release the timer */
    const int32_t hw_rc = hw_stop_stream();
    if (hw_rc != kIOReturnSuccess) return kIOReturnIOError; /* DMA stuck (spec 13.4 step 3) */
    return kIOReturnSuccess;
}

/* Spec 13.8: performFormatChange occupies two vtable slots. The standard slot
 * (kSlotAudioFormat) receives (IOAudioStream*, format, rate); the extended slot
 * (kSlotAudioFormatExtended) inserts a format-extension pointer between the
 * format and the rate. This driver validates the format/rate pair itself (spec
 * 13.7) and neither the stream pointer nor the extension carries anything the
 * driver needs, so both overrides share one body and the unused parameters are
 * silenced with (void) casts (-Wextra implies -Wunused-parameter). */
int32_t format_change(void *self, const _IOAudioStreamFormat *format,
                      const _IOAudioSampleRate *rate) noexcept {
    engine_state *es = state_for(self);
    if (!es) return kIOReturnError;
    if (format) {
        const audio_stream_format *f = reinterpret_cast<const audio_stream_format *>(format);
        if (!formats_match(*f, kStereoFormat)) {
            klog("[RAVYN-AUDIO] format rejected: not the 2-channel 16-bit LE LPCM format\n");
            return kIOReturnUnsupported;
        }
    }
    if (rate) {
        const audio_sample_rate *r = reinterpret_cast<const audio_sample_rate *>(rate);
        if (r->fraction != 0u || r->whole_hz == 0u || !calc::rate_in_mask(hw_sink_rate_mask(), r->whole_hz)) {
            klog("[RAVYN-AUDIO] rate rejected: %u Hz + fraction %u (sink mask 0x%02x)\n", r->whole_hz,
                 r->fraction, hw_sink_rate_mask());
            return kIOReturnUnsupported;
        }
        if (r->whole_hz != es->sample_rate_hz) {
            if (es->timer_armed) return kIOReturnBusy; /* rate change while running (spec 13.7) */
            es->sample_rate_hz = r->whole_hz;
            klog("[RAVYN-AUDIO] configured sample rate changed to %u Hz\n", r->whole_hz);
        }
    }
    return kIOReturnSuccess;
}

int32_t eng_format(void *self, IOAudioStream *stream, const _IOAudioStreamFormat *format,
                   const _IOAudioSampleRate *rate) noexcept {
    (void)stream;
    return format_change(self, format, rate);
}

int32_t eng_format_extended(void *self, IOAudioStream *stream, const _IOAudioStreamFormat *format,
                            const void *extension, const _IOAudioSampleRate *rate) noexcept {
    (void)stream;
    (void)extension;
    return format_change(self, format, rate);
}

/* Clip and erase share the XNU IOAudioEngine argument shape (spec 13.8, slots
 * kSlotAudioClip / kSlotAudioErase): (mixBuf, sampleBuf, firstSampleFrame,
 * numSampleFrames, format, stream). */
int32_t eng_clip(void *self, const void *mix_buf, void *sample_buf, uint32_t first_sample_frame,
                 uint32_t num_sample_frames, const _IOAudioStreamFormat *format,
                 IOAudioStream *stream) noexcept {
    engine_state *es = state_for(self);
    if (!es) return kIOReturnError;
    /* Spec 13.5 validation. */
    if (!mix_buf || !sample_buf || sample_buf != es->pcm_va || stream != es->stream || !format ||
        first_sample_frame >= kRingFrames || num_sample_frames > kRingFrames - first_sample_frame)
        return kIOReturnBadArgument;
    const audio_stream_format *f = reinterpret_cast<const audio_stream_format *>(format);
    if (!formats_match(*f, kStereoFormat)) return kIOReturnBadArgument;
    uint32_t *ring = hw_ring_base();
    if (!ring) return kIOReturnError;
    const uint8_t fs_code = current_fs_code(es);

    auto *pcm = static_cast<int16_t *>(sample_buf);
    for (uint32_t fidx = first_sample_frame; fidx < first_sample_frame + num_sample_frames; ++fidx) {
        /* Copy the two raw float bit patterns with mem_copy: no FP loads, no strict-aliasing
         * UB (spec 13.5). */
        uint32_t left_bits = 0u, right_bits = 0u;
        mem_copy(&left_bits, static_cast<const uint8_t *>(mix_buf) + 8u * fidx, 4u);
        mem_copy(&right_bits, static_cast<const uint8_t *>(mix_buf) + 8u * fidx + 4u, 4u);
        const int16_t left = calc::float_bits_to_int16(left_bits);
        const int16_t right = calc::float_bits_to_int16(right_bits);
        pcm[2u * fidx] = left;
        pcm[2u * fidx + 1u] = right;
        /* IEC 60958 subframes into the uncached DMA ring (spec 13.5). */
        ring[2u * fidx] = calc::subframe_word(left, fidx, 0u, fs_code);
        ring[2u * fidx + 1u] = calc::subframe_word(right, fidx, 1u, fs_code);
    }
    platform::dsb_sy(); /* one barrier after the loop (spec 13.5) */
    return kIOReturnSuccess;
}

int32_t eng_erase(void *self, const void *mix_buf, void *sample_buf, uint32_t first_sample_frame,
                  uint32_t num_sample_frames, const _IOAudioStreamFormat *format,
                  IOAudioStream *stream) noexcept {
    engine_state *es = state_for(self);
    if (!es) return kIOReturnError;
    const int32_t rc = kpi_IOAudioEngine_eraseOutputSamples(self, mix_buf, sample_buf, first_sample_frame,
                                                            num_sample_frames, format, stream);
    if (rc != kIOReturnSuccess) return rc;
    /* Write IEC 60958 silence frames into the corresponding DMA ring range (spec 13.3). */
    hw_ring_write_silence(first_sample_frame, num_sample_frames, current_fs_code(es));
    platform::dsb_sy();
    return rc;
}

} // namespace

/* ------------------------------------------------------------------ */
/* Spec 3.5 / 2.3 / 13: build and publish the IOAudioDevice.            */
/* ------------------------------------------------------------------ */

bool engine_register_device(const char *compatible) noexcept {
    g_compat_str = compatible;

    /* Spec 2.3 step 1: load com.apple.iokit.IOAudioFamily and verify it returns 0. */
    const int kext_rc = kpi_OSKextLoadKextWithIdentifier("com.apple.iokit.IOAudioFamily");
    klog("[RAVYN-AUDIO] IOAudioFamily load returned %d\n", kext_rc);
    if (kext_rc != 0) return false;

    /* Spec 2.3 step 2: verify runtime class instance sizes against macOS 27 ARM64. */
    const uint32_t dev_size = kpi_OSMetaClass_getClassSize(&kpi_gMetaClass_IOAudioDevice);
    const uint32_t eng_size = kpi_OSMetaClass_getClassSize(&kpi_gMetaClass_IOAudioEngine);
    const uint32_t strm_size = kpi_OSMetaClass_getClassSize(&kpi_gMetaClass_IOAudioStream);
    klog("[RAVYN-AUDIO] class sizes: IOAudioDevice=0x%x IOAudioEngine=0x%x IOAudioStream=0x%x\n", dev_size,
         eng_size, strm_size);
    if (dev_size != 0xe0u || eng_size != 0x118u || strm_size != 0x150u) {
        klog("[RAVYN-AUDIO] unexpected IOAudioFamily class sizes; aborting registration\n");
        return false;
    }

    /* Spec 2.3 step 3: bracket subclass metaclass registration. */
    void *load_handle = kpi_OSMetaClass_preModLoad("com.apple.iokit.IOAudioFamily");
    if (!load_handle) {
        klog("[RAVYN-AUDIO] preModLoad failed\n");
        return false;
    }
    const bool meta_ok =
        g_dev_meta.init("RavynHdmiAudioDevice", &kpi_gMetaClass_IOAudioDevice, 0xe0u, null_alloc_factory) &&
        g_eng_meta.init("RavynHdmiAudioEngine", &kpi_gMetaClass_IOAudioEngine, 0x118u, null_alloc_factory);
    kpi_OSMetaClass_postModLoad(load_handle);
    if (!meta_ok) {
        klog("[RAVYN-AUDIO] subclass metaclass registration failed\n");
        return false;
    }

    /* Spec 2.3 step 4: clone the base vtables and override the required slots. */
    g_dev_vtable = clone_vtable(kpi_vtable_IOAudioDevice, kpi::kVtableSlotsIOAudioDevice);
    g_eng_vtable = clone_vtable(kpi_vtable_IOAudioEngine, kpi::kVtableSlotsIOAudioEngine);
    if (!g_dev_vtable || !g_eng_vtable) {
        klog("[RAVYN-AUDIO] vtable clone allocation failed\n");
        return false;
    }
    set_vslot(g_dev_vtable, kpi::kSlotDtorD0, dev_dtor);
    set_vslot(g_dev_vtable, kpi::kSlotGetMetaClass, dev_get_meta);
    set_vslot(g_dev_vtable, kpi::kSlotAudioDeviceInitHardware, dev_init_hardware);
    set_vslot(g_eng_vtable, kpi::kSlotDtorD0, eng_dtor);
    set_vslot(g_eng_vtable, kpi::kSlotGetMetaClass, eng_get_meta);
    set_vslot(g_eng_vtable, kpi::kSlotStop, eng_stop);
    set_vslot(g_eng_vtable, kpi::kSlotFree, eng_free);
    set_vslot(g_eng_vtable, kpi::kSlotAudioEngineInitHardware, eng_init_hardware);
    set_vslot(g_eng_vtable, kpi::kSlotAudioCurrentFrame, eng_current_frame);
    set_vslot(g_eng_vtable, kpi::kSlotAudioHiRes, eng_hi_res);
    set_vslot(g_eng_vtable, kpi::kSlotAudioStartClient, eng_start_client);
    set_vslot(g_eng_vtable, kpi::kSlotAudioIncrementClients, eng_increment_clients);
    set_vslot(g_eng_vtable, kpi::kSlotAudioStartEngine, eng_start_engine);
    set_vslot(g_eng_vtable, kpi::kSlotAudioStopEngine, eng_stop_engine);
    set_vslot(g_eng_vtable, kpi::kSlotAudioFormat, eng_format);
    set_vslot(g_eng_vtable, kpi::kSlotAudioFormatExtended, eng_format_extended);
    set_vslot(g_eng_vtable, kpi::kSlotAudioClip, eng_clip);
    set_vslot(g_eng_vtable, kpi::kSlotAudioErase, eng_erase);
    klog("[RAVYN-AUDIO] IOAudioDevice/IOAudioEngine vtables patched (%u / %u slots)\n",
         kpi::kVtableSlotsIOAudioDevice, kpi::kVtableSlotsIOAudioEngine);

    /* Engine control block (the IOAudioEngine instance itself is fixed-size). */
    auto *es = static_cast<engine_state *>(kpi_IOMallocData(sizeof(engine_state)));
    if (!es) {
        klog("[RAVYN-AUDIO] engine control block allocation failed\n");
        return false;
    }
    mem_zero(es, sizeof(engine_state));
    es->sample_rate_hz = calc::preferred_rate(hw_sink_rate_mask());
    if (es->sample_rate_hz == 0u) {
        klog("[RAVYN-AUDIO] engine control block: sink advertises no LPCM rate\n");
        return false;
    }
    g_eng = es;

    /* Spec 3.5: obtain IOResources, construct/initialize/attach/start/publish. */
    IOService *resources = kpi_IOService_getResourceService();
    if (!resources) {
        klog("[RAVYN-AUDIO] IOResources unavailable\n");
        return false;
    }
    /* Typed from the start: kpi_IOService_attach/detach/registerService take
     * IOService*, while the ctor/init/start KPIs take void* and accept this
     * pointer unchanged (implicit conversion). */
    IOService *device = reinterpret_cast<IOService *>(kpi_IOMallocData(0xe0u));
    if (!device) {
        klog("[RAVYN-AUDIO] IOAudioDevice instance allocation failed\n");
        return false;
    }
    mem_zero(device, 0xe0u);
    es->device_obj = device;

    bool ok = true;
    bool attached = false;
    kpi_IOAudioDevice_ctor(device, g_dev_meta.as_meta());
    install_vptr(device, g_dev_vtable);
    kpi_OSMetaClass_instanceConstructed(g_dev_meta.as_meta());
    if (!kpi_IOAudioDevice_init(device, nullptr)) {
        klog("[RAVYN-AUDIO] IOAudioDevice init failed\n");
        ok = false;
    } else if (!kpi_IOService_attach(device, resources)) {
        klog("[RAVYN-AUDIO] IOAudioDevice attach to IOResources failed\n");
        ok = false;
    } else {
        attached = true;
        kpi_IORegistryEntry_setName(device, "RavynHdmiAudioDevice", kpi_gIOServicePlane);
        kpi_IORegistryEntry_setPropStr(device, "compatible", compatible ? compatible : "brcm,bcm2712-hdmi");
        if (!kpi_IOAudioDevice_start(device, resources)) {
            klog("[RAVYN-AUDIO] IOAudioDevice start failed\n");
            ok = false;
        } else {
            kpi_IOService_registerService(device, 0u);
            klog("[RAVYN-AUDIO] IOAudioDevice registered: compatible \"%s\", sink \"%s\"\n",
                 compatible ? compatible : "?", hw_sink_name());
        }
    }

    if (!ok) {
        if (attached) kpi_IOService_detach(device, resources);
        /* Spec 3.5: the device completed its base ctor and holds one creation reference,
         * so dispose only via kpi_OSObject_release, which runs the free and D0 slots
         * (dev_dtor frees the 0xe0 storage). Freeing the storage directly would skip
         * free() and leak or dangle whatever init/start created. */
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(device));
        es->device_obj = nullptr; /* es is driver-persistent: still valid here (spec 3.5) */
    }
    return ok;
}

} // namespace ravyn::hdmi_audio