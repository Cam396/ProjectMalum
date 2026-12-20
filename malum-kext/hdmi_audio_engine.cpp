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

namespace malum::hdmi_audio {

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

/* Spec 14 item 14 one-shot diagnostic sample: one DMA40 + MAI register snapshot with its
 * nanoseconds-since-stream-start timestamp. 28 samples x (1 x uint64 + 6 x uint32) = 896
 * bytes of driver-persistent buffer (spec 14 item 14). */
struct diag_sample {
    uint64_t t_ns;
    uint32_t cs;
    uint32_t src;
    uint32_t srci; /* bits [7:0] = A[39:32]; A = src | ((srci & 0xFF) << 32) */
    uint32_t len;
    uint32_t debug;
    uint32_t mai_ctl;
};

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

    /* Spec 13.4 step 4 loop tracking. L is published by the watchdog (its exclusive
     * owner) with __ATOMIC_RELEASE and read lock-free by kSlotAudioCurrentFrame with
     * __ATOMIC_ACQUIRE, so a concurrent caller never sees a small wrapped L paired
     * with the previous loop count. */
    uint32_t last_polled_frame = 0; /* L: last accepted frame position (atomic) */
    uint64_t t_L = 0;               /* timestamp of the last accepted position */
    uint64_t t_prev = 0;            /* previous loop timestamp; t_start is the first */
    uint64_t t_stream_start = 0;    /* t_0: stream-start timestamp */
    /* Spec 13.4 step 4/5 raw-motion tracking (revision 7): t_move is the timestamp of the
     * last observed raw DMA motion and the stall-timer reference; (a_prev, len_prev) is
     * the previous readable tick's raw (A, L_rem) snapshot, valid once raw_snap_valid.
     * A rejected reading while (A, L_rem) is changing is never a DMA stall — the two
     * fault classes separate here. */
    uint64_t t_move = 0;
    uint64_t a_prev = 0;
    uint32_t len_prev = 0;
    bool raw_snap_valid = false;
    uint32_t consecutive_rejects = 0; /* position-source fault trigger 1 counter */
    uint64_t consumed_frames = 0;     /* U: unwrapped consumed-frame count */
    uint64_t counted_wraps = 0;       /* wraps delivered to IOAudioFamily */
    uint32_t rejected_steps = 0;      /* rejected backward steps (normal + late tick) */
    uint32_t max_backward = 0;        /* largest backward distance b = N - d seen */
    uint32_t backward_log_count = 0;  /* per-stream individual backward-step log state */
    uint32_t late_ticks = 0;          /* late-tick diagnostic counter (13.4) */
    uint32_t late_log_count = 0;      /* per-stream individual late-tick log state */
    uint32_t diag_wrap_bucket = 0;    /* periodic diagnostic cadence state (14 item 12) */
    uint32_t diag_time_bucket = 0;

    /* Spec 14 item 14 one-shot first-start diagnostic capture: 8 back-to-back burst
     * samples at the first watchdog tick plus 20 poll-cadence samples, buffered in
     * memory (no klog during capture) and flushed as "[MALUM-AUDIO] diag" lines plus
     * one summary line when all 20 poll samples are captured or the stream stops
     * early. One capture per boot: diag_done stays set after the first flush. */
    bool diag_done = false;
    uint32_t diag_burst_count = 0;
    uint32_t diag_poll_count = 0;
    diag_sample diag_burst[kDiagBurstSamples];
    diag_sample diag_poll[kDiagPollSamples];

    /* Spec 13.4 trigger 2 point 1 / spec 14 item 14 summary item 3: the first-tick
     * deliberate-delay raw-rate probe. Runs exactly once per stream start, on the
     * first readable watchdog tick; the recorded (dB, measured T_probe in ns,
     * R_raw) feed the diag summary line. first_tick_probe_done stays false while
     * the DMA is unreadable so a later tick retries the one-shot. */
    bool first_tick_probe_done = false;
    uint64_t first_tick_probe_db = 0;
    uint64_t first_tick_probe_dt_ns = 0;
    uint64_t first_tick_probe_rate = 0;

    /* Spec 13.4 revision 7.2 deferred position-source fault state. On the first
     * engine start after boot, while the one-shot 20-poll capture is running, a
     * position-source fault (first-tick probe, consecutive-rejects trigger or
     * reject-path probe) is recorded here once — reason, R_raw, dB, measured
     * T_probe and the consecutive-reject count at detection — and raised through
     * the normal fault path only after the diag flush, so a broken transport on
     * tick 1 still delivers the full capture. Reset per start (13.4 step 3). */
    calc::deferred_position_fault deferred_fault = {};

    /* Spec 13.9: single atomic gain-and-mute word — bits [16:0] the unmuted Q0.16
     * gain (0..65536), bit [31] the mute bit. Value-change handlers store with
     * RELEASE; the clip override loads once per call with ACQUIRE, so no clip call
     * ever sees a torn gain/mute combination. Initial state: unity gain, unmuted. */
    uint32_t gain_mute_word = 65536u;
    uint32_t volume_log_count = 0; /* per-control bounded change-log state (14 item 13) */
    uint32_t mute_log_count = 0;

    uint32_t snap_sink_state = 0; /* sink state word captured at start (12.3) */
    uint64_t stall_mach = 0;      /* stall threshold in Mach absolute time */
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

void flush_diag(engine_state *es) noexcept; /* defined with the diag helpers below */

void fault_stop(engine_state *es, const char *reason) noexcept {
    __atomic_store_n(&es->active, false, __ATOMIC_RELEASE);
    es->post_fault_restart = true;
    flush_diag(es); /* early-stop flush of a partially-captured one-shot diag (14 item 14) */
    hw_dump_transport(reason, es->last_polled_frame); /* spec 14.9 DMA/MAI dump */
    const int32_t rc = kpi_IOAudioEngine_stopAudioEngine(es->engine_obj);
    klog("[MALUM-AUDIO] fault stop: stopAudioEngine returned 0x%x, engine state %u\n", rc,
         kpi_IOAudioEngine_getState(es->engine_obj));
}

/* Raise a position-source fault detected on this tick (spec 13.4 revision 7.2).
 * Returns true when the fault was raised now — fault log line, item 9 transport
 * dump, engine stop, no rearm — or false when it was deferred: on the first engine
 * start after boot, while the one-shot 20-poll capture is still running, the
 * detection (reason, R_raw, dB, measured T_probe, consecutive-reject count) is
 * recorded once — a later trigger in the same capture window preserves it — and
 * the stream keeps polling; the recorded fault is raised through the normal fault
 * path by raise_deferred_position_fault() only after the diag flush. Later starts
 * in the same boot keep the 7.1 behaviour: immediate fault. */
bool raise_position_fault(engine_state *es, const char *reason, uint32_t rejects, uint64_t db, uint64_t dt_ns,
                          uint64_t rate) noexcept {
    if (calc::defer_position_fault(!es->diag_done)) {
        calc::record_deferred_position_fault(es->deferred_fault, reason, rejects, db, dt_ns, rate);
        return false;
    }
    klog("[MALUM-AUDIO] position-source fault: %s: R_raw=%llu fps (probe dB=%llu bytes over "
         "%llu ns; %u consecutive rejects)\n",
         reason, rate, db, dt_ns, rejects);
    fault_stop(es, reason);
    return true;
}

/* Raise the recorded deferred position-source fault (spec 13.4 revision 7.2): the
 * one-shot capture is already flushed — every diag line and the summary logged and
 * the capture marked complete. Raise through the normal fault path: fault log line,
 * which also says the fault was deferred for the diagnostic capture, then the
 * item 9 transport dump and the engine stop via fault_stop. No rearm. */
void raise_deferred_position_fault(engine_state *es) noexcept {
    const calc::deferred_position_fault d = es->deferred_fault;
    klog("[MALUM-AUDIO] position-source fault (deferred for the diagnostic capture): %s: "
         "R_raw=%llu fps (probe dB=%llu bytes over %llu ns; %u consecutive rejects)\n",
         d.reason, d.rate, d.db, d.dt_ns, d.rejects);
    fault_stop(es, d.reason);
}

/* Deliver exactly one loop-wrap timestamp for a wrap at position offset `m_frames`
 * frames before t_now (spec 13.4 step 4): back-calculate the nanoseconds, convert to
 * Mach absolute time, clamp strictly increasing / never in the future
 * (calc::clamp_wrap_timestamp), then hand it to IOAudioFamily with the loop-count
 * increment enabled. Must run BEFORE the watchdog publishes the new wrapped L so a
 * concurrent getCurrentSampleFrame caller never sees the small wrapped L paired with
 * the previous loop count (spec 13.3 ownership rule). */
void emit_wrap_timestamp(engine_state *es, uint64_t t_now, uint64_t m_frames) noexcept {
    const calc::rate_info *ri = calc::find_rate(es->sample_rate_hz);
    const uint32_t fs = ri ? ri->hz : 48000u;
    const uint64_t dt_ns = calc::frames_to_nanoseconds(m_frames, fs);
    uint64_t dt_mach = 0;
    kpi_nanoseconds_to_absolutetime(dt_ns, &dt_mach);
    const uint64_t t_raw = (t_now >= dt_mach) ? (t_now - dt_mach) : 0u;
    /* No const: takeTimeStamp's timestamp parameter is a non-const out-pointer the
     * engine writes the loop timestamp back through. */
    uint64_t t_wrap = calc::clamp_wrap_timestamp(es->t_prev, t_now, t_raw);
    es->t_prev = t_wrap;
    ++es->counted_wraps;
    kpi_IOAudioEngine_takeTimeStamp(es->engine_obj, true, &t_wrap);
}

/* Spec 14 item 12: one periodic playback-rate and position-tracking diagnostic line
 * while a stream runs, at the bounded cadence documented in NOTES.md — one line per
 * kPeriodicWrapCadence counted wraps OR per kPeriodicTimeCadenceS seconds since
 * stream start, whichever comes first. The single fixed prefix after "[MALUM-AUDIO]"
 * is "periodic: ". */
void maybe_periodic_diagnostic(engine_state *es, uint64_t t_now) noexcept {
    uint64_t elapsed_ns = 0;
    kpi_absolutetime_to_nanoseconds(t_now - es->t_stream_start, &elapsed_ns);
    constexpr uint64_t kNsPerSecond = 1000000000ULL;
    const bool wrap_hit = es->counted_wraps >= kPeriodicWrapCadence &&
                          (es->counted_wraps / kPeriodicWrapCadence) != es->diag_wrap_bucket;
    const bool time_hit = elapsed_ns >= kPeriodicTimeCadenceS * kNsPerSecond &&
                          (elapsed_ns / kNsPerSecond) != es->diag_time_bucket;
    if (!wrap_hit && !time_hit) return;
    if (wrap_hit) es->diag_wrap_bucket = static_cast<uint32_t>(es->counted_wraps / kPeriodicWrapCadence);
    if (time_hit) es->diag_time_bucket = static_cast<uint32_t>(elapsed_ns / kNsPerSecond);
    klog("[MALUM-AUDIO] periodic: wraps=%llu elapsed=%llu ns rate=%llu fps rejected=%u "
         "max_back=%u late_ticks=%u\n",
         es->counted_wraps, elapsed_ns, calc::consumption_rate(es->consumed_frames, elapsed_ns),
         es->rejected_steps, es->max_backward, es->late_ticks);
}

/* Spec 10.4 / 13.4 trigger 2: deliberate-delay non-aliasing raw-rate probe. Takes two
 * raw-address readings (t1, A1) / (t2, A2) separated by a deliberate kpi_mach_absolute_time()
 * spin of T_probe = 750 µs (the Mach equivalent of 750,000 ns via
 * kpi_nanoseconds_to_absolutetime), so a correctly paced stream advances by several 64-byte
 * source bursts inside the window instead of one, and back-to-back MMIO reads cannot catch
 * a single burst on a healthy stream. Computes the single-wrap byte advance dB and the
 * implied frame rate R_raw from the ACTUALLY MEASURED interval t2 - t1 (never the assumed
 * 750,000 ns), and returns true when the probe measures a runaway: dB strictly exceeding
 * the burst-derived floor 2 x B_burst (hw_probe_floor_bytes: 128 bytes with
 * BURST_LENGTH = 3 + SIZE_128) AND R_raw > 4 x fs (unpaced DMA40 runs at 20x-1000x fs).
 * Returns false — no measurement, no fault — when either read is invalid or the DMA is
 * not active without error. */
bool probe_runaway(engine_state *es, uint64_t *out_db, uint64_t *out_dt_ns, uint64_t *out_rate) noexcept {
    *out_db = 0u;
    *out_dt_ns = 0u;
    *out_rate = 0u;
    const calc::rate_info *ri = calc::find_rate(es->sample_rate_hz);
    const uint32_t fs = ri ? ri->hz : 48000u;
    uint32_t k1 = 0, k2 = 0, len1 = 0, len2 = 0;
    uint64_t a1 = 0, a2 = 0;
    const uint64_t t1 = kpi_mach_absolute_time();
    if (!hw_dma_frame_index(k1, a1, len1)) return false;
    /* Deliberate spin (spec 10.4 step 2): burn the Mach equivalent of T_probe = 750 µs
     * before the second reading. The loop reads the free-running Mach counter until the
     * elapsed interval meets or exceeds the target; 64-bit subtraction makes it
     * wraparound-safe. */
    uint64_t spin_mach = 0;
    kpi_nanoseconds_to_absolutetime(kProbeSpinNs, &spin_mach);
    uint64_t t_spin = t1;
    while (t_spin - t1 < spin_mach)
        t_spin = kpi_mach_absolute_time();
    const uint64_t t2 = kpi_mach_absolute_time();
    if (!hw_dma_frame_index(k2, a2, len2)) return false;
    *out_db = calc::probe_delta_bytes(a1, a2, kRingBytes);
    kpi_absolutetime_to_nanoseconds(t2 - t1, out_dt_ns); /* the measured, not ideal, interval */
    *out_rate = calc::raw_rate_frames_per_s(*out_db, *out_dt_ns);
    return calc::probe_runaway(*out_db, *out_dt_ns, fs, hw_probe_floor_bytes(), kProbeRateFactor);
}

/* Capture one diagnostic sample into `out`: t_ns since stream start plus the full
 * DMA40 / MAI register snapshot, with no klog during capture so logging latency cannot
 * perturb DMA or timer timing (spec 14 item 14). */
bool diag_capture_one(engine_state *es, uint64_t t_snapshot, diag_sample &out) noexcept {
    hw_transport_snapshot snap = {};
    if (!hw_read_transport_snapshot(snap)) return false;
    uint64_t t_ns = 0;
    kpi_absolutetime_to_nanoseconds(t_snapshot - es->t_stream_start, &t_ns);
    out.t_ns = t_ns;
    out.cs = snap.cs;
    out.src = snap.src;
    out.srci = snap.srci;
    out.len = snap.len;
    out.debug = snap.debug;
    out.mai_ctl = snap.mai_ctl;
    return true;
}

/* Fold every captured sample's A into one array (raw 40-bit address reconstruction). */
uint32_t diag_collect_addresses(const diag_sample *samples, uint32_t count, uint64_t *out) noexcept {
    uint32_t n = 0;
    for (uint32_t i = 0; i < count; ++i) {
        out[n++] =
            static_cast<uint64_t>(samples[i].src) | ((static_cast<uint64_t>(samples[i].srci & 0xFFu)) << 32);
    }
    return n;
}

/* Spec 14 item 14: flush the one-shot first-start diagnostic buffer — one
 * "[MALUM-AUDIO] diag" line per captured sample plus one summary line reporting
 * (1) per-poll-sample movement in bytes and frames (min/mean/max/total via single-wrap
 * ring arithmetic), (2) the burst-implied consumption rate over the full burst span
 * t_7 - t_0, (3) the first-tick deliberate-delay raw-rate probe result (spec 10.4:
 * dB bytes, measured T_probe in ns, R_raw frames/s; all zero when no measurement was
 * ever taken), and (4) whether HDMI_MAI_CTL BUSY (bit 14), FULL (bit 11) and EMPTY
 * (bit 10) changed across all captured samples. Idempotent: diag_done marks the
 * one-shot complete so later starts in the same boot do not repeat the capture. */
void flush_diag(engine_state *es) noexcept {
    if (es->diag_done) return;
    es->diag_done = true;
    for (uint32_t i = 0; i < es->diag_burst_count; ++i) {
        const diag_sample &s = es->diag_burst[i];
        klog("[MALUM-AUDIO] diag burst[%u]: t=%llu ns CS=0x%08x SRC=0x%08x SRCI=0x%08x "
             "LEN=0x%08x DEBUG=0x%08x CTL=0x%08x\n",
             i, s.t_ns, s.cs, s.src, s.srci, s.len, s.debug, s.mai_ctl);
    }
    for (uint32_t i = 0; i < es->diag_poll_count; ++i) {
        const diag_sample &s = es->diag_poll[i];
        klog("[MALUM-AUDIO] diag poll[%u]: t=%llu ns CS=0x%08x SRC=0x%08x SRCI=0x%08x "
             "LEN=0x%08x DEBUG=0x%08x CTL=0x%08x\n",
             i, s.t_ns, s.cs, s.src, s.srci, s.len, s.debug, s.mai_ctl);
    }
    /* Summary item 1: per-poll-sample movement in bytes and frames. */
    uint64_t poll_addrs[kDiagPollSamples];
    const uint32_t poll_n = diag_collect_addresses(es->diag_poll, es->diag_poll_count, poll_addrs);
    const calc::diag_move_stats move = calc::diag_movement_summary(poll_addrs, poll_n, kRingBytes);
    /* Summary item 2: burst-implied consumption rate over the full burst span t_7 - t_0. */
    uint64_t burst_addrs[kDiagBurstSamples];
    const uint32_t burst_n = diag_collect_addresses(es->diag_burst, es->diag_burst_count, burst_addrs);
    uint64_t burst_db = 0u;
    for (uint32_t i = 1u; i < burst_n; ++i)
        burst_db += calc::probe_delta_bytes(burst_addrs[i - 1u], burst_addrs[i], kRingBytes);
    uint64_t burst_dt = 0u;
    if (burst_n >= 2u) burst_dt = es->diag_burst[burst_n - 1u].t_ns - es->diag_burst[0].t_ns;
    uint64_t bytes_per_s = 0u, frames_per_s = 0u;
    calc::diag_burst_rate(burst_db, burst_dt, &bytes_per_s, &frames_per_s);
    /* Summary item 3: BUSY / FULL / EMPTY change detection across all captured samples.
     * Fold every CTL word into an OR and an AND; a bit that took both values across
     * samples makes the two disagree (calc::ctl_flag_change_mask). */
    uint32_t changed = 0u;
    if (es->diag_burst_count + es->diag_poll_count > 0u) {
        uint32_t ctl_or = 0u;
        uint32_t ctl_and = 0xFFFFFFFFu;
        for (uint32_t i = 0; i < es->diag_burst_count; ++i) {
            ctl_or |= es->diag_burst[i].mai_ctl;
            ctl_and &= es->diag_burst[i].mai_ctl;
        }
        for (uint32_t i = 0; i < es->diag_poll_count; ++i) {
            ctl_or |= es->diag_poll[i].mai_ctl;
            ctl_and &= es->diag_poll[i].mai_ctl;
        }
        changed = calc::ctl_flag_change_mask(ctl_or, ctl_and);
    }
    klog("[MALUM-AUDIO] diag summary: poll move total=%llu bytes (min=%u mean=%u max=%u; "
         "frames min=%u mean=%u max=%u) | burst %u samples: %llu bytes/s %llu frames/s "
         "(dB=%llu over %llu ns) | first-tick probe: dB=%llu bytes over %llu ns -> R_raw=%llu "
         "fps | CTL changed: BUSY=%s FULL=%s EMPTY=%s\n",
         move.total_bytes, move.min_bytes, move.mean_bytes, move.max_bytes, move.min_frames, move.mean_frames,
         move.max_frames, es->diag_burst_count, bytes_per_s, frames_per_s, burst_db, burst_dt,
         es->first_tick_probe_db, es->first_tick_probe_dt_ns, es->first_tick_probe_rate,
         (changed & kMaiCtlBusy) ? "yes" : "no", (changed & kMaiCtlFull) ? "yes" : "no",
         (changed & kMaiCtlEmpty) ? "yes" : "no");
}

/* Spec 14 item 14 one-shot first-start capture, driven from the watchdog tick:
 * - First tick: 8 back-to-back burst samples with zero sleep or delay between them,
 *   then poll sample 1 (taken alongside the burst, spec 14 item 14).
 * - Ticks 2..20: poll samples 2..20 at the normal watchdog poll period.
 * - When all 20 poll samples are captured, flush immediately; the early-stop paths
 *   (fault or client stop) flush whatever was captured via flush_diag.
 * The 8-sample zero-delay burst is diagnostic ONLY (spec 13.4 / 14 item 14): it must
 * never trigger a position-source fault — only the deliberate-delay T_probe = 750 µs
 * probe (probe_runaway above, run at the first tick of every stream start, on the
 * first rejected reading and at the consecutive-rejects threshold) may. */
void diag_capture_tick(engine_state *es, uint64_t t_now) noexcept {
    if (es->diag_done) return;
    if (es->diag_burst_count == 0u) {
        for (uint32_t i = 0; i < kDiagBurstSamples; ++i) {
            diag_sample s = {};
            if (diag_capture_one(es, kpi_mach_absolute_time(), s)) es->diag_burst[es->diag_burst_count++] = s;
        }
    }
    if (es->diag_poll_count < kDiagPollSamples) {
        diag_sample s = {};
        if (diag_capture_one(es, t_now, s)) es->diag_poll[es->diag_poll_count++] = s;
    }
    if (es->diag_poll_count >= kDiagPollSamples) flush_diag(es);
}

void watchdog_tick(engine_state *es) noexcept {
    if (!__atomic_load_n(&es->active, __ATOMIC_ACQUIRE)) return;
    const uint64_t t_now = kpi_mach_absolute_time();

    /* Spec 13.4 step 3: link still ready, same sink generation, unchanged clock registers. */
    const bool link_ok = hw_link_ready() && hw_sink_state() == es->snap_sink_state;
    const bool clock_ok = hw_clocks_unchanged();
    if (!(link_ok && clock_ok)) {
        fault_stop(es, link_ok ? "clock changed under the running stream" : "link lost");
        return;
    }

    /* Spec 13.4 trigger 2, point 1: the first watchdog tick of every stream start runs
     * the deliberate-delay T_probe = 750 µs probe exactly once, when the DMA is active
     * and readable. The probe itself returns no measurement (all outputs zero, dt_ns = 0)
     * when either read is invalid, so first_tick_probe_done stays false and a later
     * tick retries the one-shot until a measurement exists. A valid measurement is
     * recorded for the spec 14 item 14 summary. Revision 7.2: a runaway measured here
     * does NOT stop the tick — the detection goes through the position-source fault
     * check below, after this tick's reading has been classified, so the recorded
     * detection carries the consecutive-reject count at detection (spec 16.9 seq 5).
     * probe_measured marks the per-tick "a probe already measured" state so the
     * reject-path triggers below never spin twice on the same tick. */
    bool probe_measured = false;
    bool first_tick_runaway = false;
    if (!es->first_tick_probe_done) {
        uint64_t db = 0, dt_probe_ns = 0, rate = 0;
        const bool run = probe_runaway(es, &db, &dt_probe_ns, &rate);
        if (dt_probe_ns > 0u) { /* a valid measurement happened: record it for 14 item 14 */
            probe_measured = true;
            es->first_tick_probe_done = true;
            es->first_tick_probe_db = db;
            es->first_tick_probe_dt_ns = dt_probe_ns;
            es->first_tick_probe_rate = rate;
            if (run) first_tick_runaway = true;
        }
    }

    uint32_t k = 0;
    uint64_t a = 0;       /* raw 40-bit DMA source address A (spec 10.4 step 2) */
    uint32_t len_rem = 0; /* live remaining byte count L_rem (spec 10.4 step 2) */
    if (hw_dma_frame_index(k, a, len_rem)) {
        /* Spec 14 item 14: one-shot first-start capture. The 8-sample back-to-back
         * burst is diagnostic only and never raises a fault (spec 13.4 / 14 item 14);
         * only the deliberate-delay probe above and below may. */
        diag_capture_tick(es, t_now);

        /* Spec 13.4 revision 7.2: if the one-shot capture just completed — poll 20
         * captured, diag_capture_tick flushed every diag line and the summary and
         * marked the capture complete — raise the recorded deferred position-source
         * fault through the normal fault path now: fault log line (which also says it
         * was deferred for the diagnostic capture) + item 9 transport dump + engine
         * stop, no rearm. */
        if (es->diag_done && es->deferred_fault.pending) {
            raise_deferred_position_fault(es);
            return;
        }

        /* Spec 13.4 step 4 raw-motion tracking (stall separation): reset t_move on any
         * (A, L_rem) change, regardless of whether k is accepted or rejected by the
         * forward-distance filter below — a reading rejected as an apparent backward
         * step while (A, L_rem) is changing is never a DMA stall. The first readable
         * tick of a stream only records the snapshot; it advances t_move when the
         * channel is not parked at the ring head with the full remaining count. */
        const bool first = !es->raw_snap_valid;
        const bool moved =
            calc::raw_moved(a, len_rem, first, es->a_prev, es->len_prev, hw_ring_phys(), kRingBytes);
        if (first) {
            es->a_prev = a;
            es->len_prev = len_rem;
            es->raw_snap_valid = true;
            if (moved) es->t_move = t_now;
        } else if (moved) {
            es->a_prev = a;
            es->len_prev = len_rem;
            es->t_move = t_now;
        }

        const uint32_t L = es->last_polled_frame;
        constexpr uint32_t N = kRingFrames;
        /* Elapsed time since the last accepted position -> nominal expected frame
         * advance E (spec 13.4 step 4; overflow-safe split inside the calc). */
        uint64_t dt_ns = 0;
        kpi_absolutetime_to_nanoseconds(t_now - es->t_L, &dt_ns);
        const calc::rate_info *ri = calc::find_rate(es->sample_rate_hz);
        const uint32_t fs = ri ? ri->hz : 48000u;
        const uint64_t E = calc::expected_frames(dt_ns, fs);

        if (E < (N >> 1)) {
            /* Normal tick: forward-distance wrap detection (spec 13.4 step 4). */
            const calc::normal_tick_class cls = calc::classify_normal_tick(L, k, N);
            switch (cls) {
            case calc::normal_tick_class::no_progress:
                /* d = 0: do not update L, t_L, U, t_move or the consecutive-rejected
                 * counter; the stall timer keeps advancing. */
                break;
            case calc::normal_tick_class::progress:
            case calc::normal_tick_class::wrap: {
                es->t_L = t_now;
                es->consecutive_rejects = 0u; /* accepted reading: reset the fault counter */
                if (cls == calc::normal_tick_class::wrap) {
                    /* Ring wrap (k < L): exactly one wrap timestamp, back-calculated
                     * from m = k and delivered BEFORE publishing the new L. */
                    emit_wrap_timestamp(es, t_now, k);
                }
                es->consumed_frames += calc::forward_distance(L, k, N); /* U += d */
                __atomic_store_n(&es->last_polled_frame, k, __ATOMIC_RELEASE);
                break;
            }
            case calc::normal_tick_class::reject: {
                /* Apparent backward step (d >= N/2): noise or a read racing a
                 * control-block reload — neither wrap nor progress. L, t_L and U are
                 * untouched (t_move was already updated above if (A, L_rem) moved). */
                ++es->rejected_steps;
                ++es->consecutive_rejects; /* position-source fault trigger 1 counter */
                const uint32_t b = N - calc::forward_distance(L, k, N); /* 1..6144 */
                if (b > es->max_backward) es->max_backward = b;
                if (es->backward_log_count < kBackwardStepLogCap) {
                    es->backward_log_count++;
                    klog("[MALUM-AUDIO] backward step rejected: A=0x%010llx k=%u L=%u b=%u\n", a, k, L, b);
                }
                break;
            }
            }
        } else {
            /* Late tick (E >= N/2): elapsed-time disambiguation (spec 13.4 step 4).
             * Forward distance alone cannot separate a genuine advance of >= N/2
             * frames (or full revolutions) from an apparent backward step. */
            ++es->late_ticks;
            const uint32_t d = calc::forward_distance(L, k, N);
            if (d == 0u) {
                /* d = 0: no progress. A genuinely stalled channel always reads k = L,
                 * so refusing to infer wraps here guarantees it can never invent one.
                 * Neither L nor any counter is touched. */
            } else {
                const uint64_t q = calc::late_tick_revolutions(E, d, N);
                const uint64_t a_adv = q * N + d; /* unwrapped candidate advance */
                const bool accepted = calc::late_tick_accept(a_adv, E, N);
                uint64_t w = 0u; /* wraps delivered; only computed when accepted (16.9) */
                if (accepted) {
                    w = q + ((k < L) ? 1u : 0u); /* exact wrap count */
                    for (uint64_t i = 1u; i <= w; ++i)
                        emit_wrap_timestamp(es, t_now, (w - i) * N + k); /* oldest first */
                    es->consumed_frames += a_adv;                        /* U += A_adv */
                    es->t_L = t_now;
                    es->consecutive_rejects = 0u; /* accepted reading: reset the fault counter */
                    __atomic_store_n(&es->last_polled_frame, k, __ATOMIC_RELEASE);
                } else {
                    /* |A_adv - E| > N/4: reject without inventing wraps or advancing
                     * L; the stall timer keeps running. */
                    ++es->rejected_steps;
                    ++es->consecutive_rejects; /* position-source fault trigger 1 counter */
                }
                if (es->late_log_count < kLateTickLogCap) {
                    es->late_log_count++;
                    klog("[MALUM-AUDIO] late tick: dt_ns=%llu E=%llu L=%u k=%u w=%llu %s\n", dt_ns, E, L, k,
                         w, accepted ? "accepted" : "rejected");
                }
            }
        }

        /* Position-source fault check (spec 13.4, distinct fault class from a DMA
         * stall): trigger 1 = the consecutive-rejected-reading counter reaches
         * kConsecutiveRejectFault (5 ≈ 50 ms at the 10 ms poll period); trigger 2 =
         * the deliberate-delay 750 µs probe — run here on the first rejected reading
         * and at the fault trigger, unless a probe already measured on this very tick
         * (the first-tick probe above, spec 13.4 "if not already measured on the same
         * tick") — measuring more than the burst-derived floor 2 x B_burst
         * (hw_probe_floor_bytes) at R_raw > 4 x fs. The first-tick probe's own runaway
         * detection (first_tick_runaway) is handled here too, AFTER this tick's reading
         * has been classified, so the recorded detection carries the consecutive-reject
         * count at detection (spec 16.9 seq 5 row 1).
         * Revision 7.2: raise_position_fault defers the fault while the one-shot
         * first-start capture is running — the detection is recorded once and raised
         * through the normal fault path only after the diag flush; every later start
         * in the same boot faults immediately (7.1 behaviour). Returns true when the
         * fault was raised now (engine stopped, no rearm). */
        const char *pos_reason = nullptr;
        uint64_t pos_db = 0, pos_dt = 0, pos_rate = 0;
        if (first_tick_runaway) {
            pos_reason = "first-tick probe measured a runaway DMA rate";
            pos_db = es->first_tick_probe_db;
            pos_dt = es->first_tick_probe_dt_ns;
            pos_rate = es->first_tick_probe_rate;
        } else if (!probe_measured &&
                   (es->consecutive_rejects >= kConsecutiveRejectFault || es->consecutive_rejects == 1u)) {
            uint64_t db = 0, dt_probe_ns = 0, rate = 0;
            const bool run = probe_runaway(es, &db, &dt_probe_ns, &rate);
            if (run || es->consecutive_rejects >= kConsecutiveRejectFault) {
                pos_reason = "moving DMA with implausible or runaway readings";
                pos_db = db;
                pos_dt = dt_probe_ns;
                pos_rate = rate;
            }
        }
        if (pos_reason &&
            raise_position_fault(es, pos_reason, es->consecutive_rejects, pos_db, pos_dt, pos_rate))
            return;
        maybe_periodic_diagnostic(es, t_now);
    }

    /* Spec 13.4 step 5: stall handling. The stall timer runs from t_move, the last raw
     * DMA motion: a fault fires when (A, L_rem) stayed completely unchanged — or the
     * DMA position was unreadable because (CS & (ACTIVE | ERR)) != ACTIVE — for the
     * whole stall threshold. A moving-but-aliased channel resets t_move every tick and
     * can never false-stall; it faults as a position-source fault instead. */
    if ((t_now - es->t_move) >= es->stall_mach) {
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
        klog("[MALUM-AUDIO] engine construction failed: no memory for the 0x118-byte instance\n");
        return false;
    }
    mem_zero(engine, 0x118u);
    kpi_IOAudioEngine_ctor(engine, g_eng_meta.as_meta());
    install_vptr(engine, g_eng_vtable);
    kpi_OSMetaClass_instanceConstructed(g_eng_meta.as_meta());
    klog("[MALUM-AUDIO] IOAudioEngine instance constructed\n");

    /* Spec 2.3 step 6 / 13.3 step 4: the mandatory init before the engine reaches any
     * other IOKit call. The C2 base ctor does not allocate the IORegistryEntry registry
     * table, leaving the pointer at offset 0x10 null; activateAudioEngine attaches the
     * engine via IOService::attach -> IORegistryEntry::attachToParent, which loads that
     * pointer and dereferences +0x8, so skipping init faults at FAR 0x8 (the round-4
     * panic). On failure: log, drop the creation reference, return false. */
    if (!kpi_IOAudioEngine_init(engine, nullptr)) {
        klog("[MALUM-AUDIO] engine init failed: dropping the creation reference\n");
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
        klog("[MALUM-AUDIO] activateAudioEngine failed: 0x%x\n", act);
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

/* ------------------------------------------------------------------ */
/* Spec 13.9: software volume / mute value-change handlers. IOAudioFamily */
/* invokes both serialized on the engine's IOWorkLoop; the clip override  */
/* may run concurrently on another thread, hence the single atomic state   */
/* word published here with RELEASE (spec 13.9 concurrency rule).         */
/* ------------------------------------------------------------------ */

int32_t volume_change_handler(OSObject *target, IOAudioControl *control, int32_t oldValue,
                              int32_t newValue) noexcept {
    (void)control;
    engine_state *es = state_for(target);
    if (!es) return kIOReturnError;
    if (newValue < 0 || newValue > 176) return kIOReturnBadArgument; /* reject without changing state */
    const uint32_t g = calc::volume_gain(static_cast<uint32_t>(newValue));
    uint32_t word = __atomic_load_n(&es->gain_mute_word, __ATOMIC_RELAXED);
    word = (word & 0x80000000u) | g; /* keep the mute bit, replace the gain field */
    __atomic_store_n(&es->gain_mute_word, word, __ATOMIC_RELEASE);
    if (es->volume_log_count < kControlLogCap) {
        es->volume_log_count++;
        klog("[MALUM-AUDIO] volume change %d -> %d (Q0.16 gain %u)\n", oldValue, newValue, g);
    }
    return kIOReturnSuccess;
}

int32_t mute_change_handler(OSObject *target, IOAudioControl *control, int32_t oldValue,
                            int32_t newValue) noexcept {
    (void)control;
    engine_state *es = state_for(target);
    if (!es) return kIOReturnError;
    if (newValue != 0 && newValue != 1) return kIOReturnBadArgument; /* reject without changing state */
    uint32_t word = __atomic_load_n(&es->gain_mute_word, __ATOMIC_RELAXED);
    word = (word & 0x1FFFFu) | ((newValue != 0) ? 0x80000000u : 0u); /* keep the gain */
    __atomic_store_n(&es->gain_mute_word, word, __ATOMIC_RELEASE);
    if (es->mute_log_count < kControlLogCap) {
        es->mute_log_count++;
        klog("[MALUM-AUDIO] mute change %d -> %d (%s)\n", oldValue, newValue,
             newValue != 0 ? "muted" : "unmuted");
    }
    return kIOReturnSuccess;
}

bool eng_init_hardware(void *self, IOService *provider) noexcept {
    engine_state *es = state_for(self);
    if (!es) return false;
    if (!kpi_IOAudioEngine_initHardware(self, provider)) return false;
    klog("[MALUM-AUDIO] engine initHardware: rate %u Hz, buffer %u frames, offset %u frames\n",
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
        klog("[MALUM-AUDIO] engine initHardware: PCM buffer allocation failed\n");
        return false;
    }
    es->pcm_desc = buf;
    es->pcm_va = kpi_IOBufferMemoryDescriptor_getBytesNoCopy(buf);
    if (!es->pcm_va) {
        klog("[MALUM-AUDIO] engine initHardware: PCM buffer virtual address unavailable\n");
        return false;
    }
    mem_zero(es->pcm_va, kRingFrames * 2u * 2u);

    /* Output stream: direction 0, starting channel ID 1, name = sink name (spec 13.1). */
    IOAudioStream *stream = kpi_IOAudioStream_alloc(&kpi_gMetaClass_IOAudioStream);
    if (!stream) {
        klog("[MALUM-AUDIO] engine initHardware: IOAudioStream allocation failed\n");
        return false;
    }
    es->stream = stream;
    if (!kpi_IOAudioStream_initWithAudioEngine(stream, reinterpret_cast<IOAudioEngine *>(self), 0u, 1u,
                                               hw_sink_name(), nullptr)) {
        klog("[MALUM-AUDIO] engine initHardware: IOAudioStream init failed\n");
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
        klog("[MALUM-AUDIO] engine initHardware: addAudioStream failed\n");
        return false;
    }
    klog("[MALUM-AUDIO] IOAudioStream attached: %u rate entries, format 'lpcm'/'sint' 16-bit stereo\n",
         advertised);

    /* Spec 13.9: master software output volume and mute controls. Initialize the
     * driver's gain/mute state word to unity gain / unmuted BEFORE creating the
     * controls. Neither creation nor attachment is fatal: log and continue with the
     * remaining defaults. Per control, in order: create (nullptr = log + skip),
     * register the value-change handler with the engine instance as target, attach
     * via addDefaultAudioControl (log non-success return code), then unconditionally
     * drop the caller's creation reference (on success the engine retains the
     * control; on failure the release disposes of the orphan). */
    __atomic_store_n(&es->gain_mute_word, 65536u, __ATOMIC_RELEASE);

    IOAudioControl *vol = kpi_IOAudioLevelControl_createVolumeControl(
        176 /* initialValue: unity */, 0 /* minValue: silent */, 176 /* maxValue: unity */,
        -4340226 /* minDB: -66.2266 dB in IOFixed 16.16 */, 0 /* maxDB: 0.0 dB */, 0u /* channelID: all */,
        "All", 0u /* cntrlID: volume */, 0x6F757470u /* 'outp' */);
    if (!vol) {
        klog("[MALUM-AUDIO] engine initHardware: volume control creation failed "
             "(continuing with unity gain)\n");
    } else {
        kpi_IOAudioControl_setValueChangeHandler(vol, volume_change_handler,
                                                 reinterpret_cast<OSObject *>(self));
        const int32_t arc = kpi_IOAudioEngine_addDefaultAudioControl(self, vol);
        if (arc != kIOReturnSuccess)
            klog("[MALUM-AUDIO] engine initHardware: volume control attachment failed: 0x%x\n", arc);
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(vol));
    }

    IOAudioControl *mute =
        kpi_IOAudioToggleControl_createMuteControl(false /* initialValue: unmuted */, 0u /* channelID: all */,
                                                   "All", 1u /* cntrlID: mute */, 0x6F757470u /* 'outp' */);
    if (!mute) {
        klog("[MALUM-AUDIO] engine initHardware: mute control creation failed "
             "(continuing unmuted)\n");
    } else {
        kpi_IOAudioControl_setValueChangeHandler(mute, mute_change_handler,
                                                 reinterpret_cast<OSObject *>(self));
        const int32_t arc = kpi_IOAudioEngine_addDefaultAudioControl(self, mute);
        if (arc != kIOReturnSuccess)
            klog("[MALUM-AUDIO] engine initHardware: mute control attachment failed: 0x%x\n", arc);
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(mute));
    }
    return true;
}

uint32_t eng_current_frame(void *self) noexcept {
    engine_state *es = state_for(self);
    if (!es) return 0u;
    /* Spec 13.3: lock-free atomic loads only (this override may run concurrently on
     * any thread, including real-time CoreAudio threads); never writes L, never calls
     * takeTimeStamp, never touches watchdog state. */
    const uint32_t last = __atomic_load_n(&es->last_polled_frame, __ATOMIC_ACQUIRE);
    uint32_t k = 0;
    uint64_t a = 0;
    uint32_t len_rem = 0;
    const bool live = __atomic_load_n(&es->active, __ATOMIC_ACQUIRE) && hw_dma_frame_index(k, a, len_rem);
    return calc::select_current_frame(last, k, live, kRingFrames);
}

bool eng_hi_res(void *self) noexcept {
    (void)self;
    return false; /* no high-resolution interval reporting (spec 13.3) */
}

int32_t eng_start_client(void *self, IOAudioEngineUserClient *client) noexcept {
    engine_state *es = state_for(self);
    if (es) {
        klog("[MALUM-AUDIO] startClient: engine state %u, device power state %u, pending power state "
             "%u\n",
             kpi_IOAudioEngine_getState(self),
             es->device_obj ? kpi_IOAudioDevice_getPowerState(es->device_obj) : 0u,
             es->device_obj ? kpi_IOAudioDevice_getPendingPowerState(es->device_obj) : 0u);
    }
    const int32_t rc = kpi_IOAudioEngine_startClient(self, client);
    klog("[MALUM-AUDIO] startClient: returned 0x%x\n", rc);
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
            klog("[MALUM-AUDIO] post-fault restart failed: 0x%x\n", r2);
            return r2;
        }
        es->post_fault_restart = false;
        klog("[MALUM-AUDIO] post-fault restart succeeded\n");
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
        klog("[MALUM-AUDIO] startEngine: no work loop on the engine\n");
        return kNoResourcesReturn; /* 0xe00002be kIOReturnNoResources */
    }
    IOTimerEventSource *timer =
        kpi_IOTimerEventSource_create(0xFFu /* kIOTimerEventSourceOptionsPriorityWorkLoop */,
                                      reinterpret_cast<OSObject *>(self), watchdog_trampoline);
    if (!timer) {
        klog("[MALUM-AUDIO] startEngine: watchdog timer creation failed\n");
        return kIOReturnNoMemory;
    }
    es->timer = timer;
    es->timer_armed = true;
    if (kpi_IOWorkLoop_addEventSource(wl, reinterpret_cast<IOEventSource *>(timer)) != kIOReturnSuccess) {
        klog("[MALUM-AUDIO] startEngine: failed to add the watchdog timer to the work loop\n");
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(timer));
        es->timer = nullptr;
        es->timer_armed = false;
        return kNoResourcesReturn;
    }

    /* Spec 13.4 step 3: reset the loop tracking and zero the PCM buffer. L is
     * published atomically with release ordering so a concurrent
     * getCurrentSampleFrame never sees a stale wrapped position. */
    __atomic_store_n(&es->last_polled_frame, 0u, __ATOMIC_RELEASE);
    es->consumed_frames = 0u; /* U */
    es->counted_wraps = 0u;
    es->rejected_steps = 0u;
    es->max_backward = 0u;
    es->backward_log_count = 0u;
    es->late_ticks = 0u;
    es->late_log_count = 0u;
    es->diag_wrap_bucket = 0u;
    es->diag_time_bucket = 0u;
    /* Spec 13.4 revision 7: reset the raw-motion snapshot (stall separation), the
     * consecutive-rejected-reading counter (position-source fault trigger 1) and the
     * derived raw-rate probe state. Spec 13.4 step 3 also resets the per-stream
     * first-tick raw-rate probe flag, so every stream start probes its first tick. */
    es->raw_snap_valid = false;
    es->a_prev = 0u;
    es->len_prev = 0u;
    es->consecutive_rejects = 0u;
    es->first_tick_probe_done = false;
    es->first_tick_probe_db = 0u;
    es->first_tick_probe_dt_ns = 0u;
    es->first_tick_probe_rate = 0u;
    /* Spec 13.4 revision 7.2 step 3: reset the deferred position-source fault state
     * (pending flag and the recorded fault fields) per start. */
    es->deferred_fault = calc::deferred_position_fault{};
    if (es->pcm_va) mem_zero(es->pcm_va, kRingFrames * 2u * 2u);

    /* Spec 13.4 step 4: start the hardware. On failure return 0xe00002d7 (kIOReturnOffline
     * per IOKit/IOReturn.h; note vma2_kpi.hpp's kIOReturnOffline alias is 0xe00002d9). */
    const int32_t hw_rc = hw_start_stream(es->sample_rate_hz);
    if (hw_rc != kIOReturnSuccess) {
        klog("[MALUM-AUDIO] startEngine: hardware start failed: 0x%x\n", hw_rc);
        kpi_IOWorkLoop_removeEventSource(wl, reinterpret_cast<IOEventSource *>(timer));
        kpi_OSObject_release(reinterpret_cast<const OSObject *>(timer));
        es->timer = nullptr;
        es->timer_armed = false;
        return kOfflineReturn;
    }

    /* Spec 13.4 step 5: initial loop-0 anchor timestamp. Sample t_start, hand its
     * address to takeTimeStamp with the loop-count increment disabled, then t_start
     * becomes t_prev (the first previous loop timestamp), t_L, the raw-motion
     * reference t_move the stall timer runs from, and the stream-start t_0. */
    uint64_t t_start = kpi_mach_absolute_time();
    kpi_IOAudioEngine_takeTimeStamp(self, false, &t_start);
    es->t_prev = t_start;
    es->t_L = t_start;
    es->t_move = t_start;
    es->t_stream_start = t_start;

    /* Spec 13.4 step 6: convert the stall threshold to Mach absolute time, snapshot
     * the sink state word, and arm the watchdog for the poll period. On arm failure,
     * stop the hardware and return the error. */
    kpi_nanoseconds_to_absolutetime(static_cast<uint64_t>(kWatchdogStallMs) * 1000000ULL, &es->stall_mach);
    es->snap_sink_state = hw_sink_state();
    if (kpi_IOTimerEventSource_setTimeoutMS(timer, kWatchdogPollMs) != kIOReturnSuccess) {
        klog("[MALUM-AUDIO] startEngine: watchdog timer arm failure\n");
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
    klog("[MALUM-AUDIO] startEngine: stream active at %u Hz, watchdog poll %u ms, stall %u ms\n",
         es->sample_rate_hz, kWatchdogPollMs, kWatchdogStallMs);
    return kIOReturnSuccess;
}

int32_t eng_stop_engine(void *self) noexcept {
    engine_state *es = state_for(self);
    if (!es) return kIOReturnError;
    __atomic_store_n(&es->active, false, __ATOMIC_RELEASE); /* spec 13.4 step 1 */
    disarm_watchdog(es); /* cancel + remove from the work loop + release the timer */
    flush_diag(es);      /* early-stop flush of the one-shot diag capture (spec 14 item 14) */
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
            klog("[MALUM-AUDIO] format rejected: not the 2-channel 16-bit LE LPCM format\n");
            return kIOReturnUnsupported;
        }
    }
    if (rate) {
        const audio_sample_rate *r = reinterpret_cast<const audio_sample_rate *>(rate);
        if (r->fraction != 0u || r->whole_hz == 0u || !calc::rate_in_mask(hw_sink_rate_mask(), r->whole_hz)) {
            klog("[MALUM-AUDIO] rate rejected: %u Hz + fraction %u (sink mask 0x%02x)\n", r->whole_hz,
                 r->fraction, hw_sink_rate_mask());
            return kIOReturnUnsupported;
        }
        if (r->whole_hz != es->sample_rate_hz) {
            if (es->timer_armed) return kIOReturnBusy; /* rate change while running (spec 13.7) */
            es->sample_rate_hz = r->whole_hz;
            klog("[MALUM-AUDIO] configured sample rate changed to %u Hz\n", r->whole_hz);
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

    /* Spec 13.9: load the atomic gain-and-mute word ONCE per clip call (ACQUIRE) so no
     * call sees a torn gain/mute state. Bits [16:0] the unmuted Q0.16 gain, bit [31]
     * the mute bit; a muted word yields effective gain 0. */
    const uint32_t gwm = __atomic_load_n(&es->gain_mute_word, __ATOMIC_ACQUIRE);
    const uint32_t g = (gwm >> 31) ? 0u : (gwm & 0x1FFFFu);

    auto *pcm = static_cast<int16_t *>(sample_buf);
    for (uint32_t fidx = first_sample_frame; fidx < first_sample_frame + num_sample_frames; ++fidx) {
        /* Copy the two raw float bit patterns with mem_copy: no FP loads, no strict-aliasing
         * UB (spec 13.5). */
        uint32_t left_bits = 0u, right_bits = 0u;
        mem_copy(&left_bits, static_cast<const uint8_t *>(mix_buf) + 8u * fidx, 4u);
        mem_copy(&right_bits, static_cast<const uint8_t *>(mix_buf) + 8u * fidx + 4u, 4u);
        const int16_t left = calc::float_bits_to_int16(left_bits);
        const int16_t right = calc::float_bits_to_int16(right_bits);
        /* Software volume and mute scaling (spec 13.9), applied after the float32->int16
         * conversion and before IEC 60958 packing: the SAME scaled samples feed both the
         * PCM buffer and the DMA ring subframes. */
        const int16_t left_scaled = calc::scale_sample(left, g);
        const int16_t right_scaled = calc::scale_sample(right, g);
        pcm[2u * fidx] = left_scaled;
        pcm[2u * fidx + 1u] = right_scaled;
        /* IEC 60958 subframes into the uncached DMA ring (spec 13.5): valid B/M/W
         * preambles, channel-status bits and even parity even when scaled to 0. */
        ring[2u * fidx] = calc::subframe_word(left_scaled, fidx, 0u, fs_code);
        ring[2u * fidx + 1u] = calc::subframe_word(right_scaled, fidx, 1u, fs_code);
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
    klog("[MALUM-AUDIO] IOAudioFamily load returned %d\n", kext_rc);
    if (kext_rc != 0) return false;

    /* Spec 2.3 step 2: verify runtime class instance sizes against macOS 27 ARM64. */
    const uint32_t dev_size = kpi_OSMetaClass_getClassSize(&kpi_gMetaClass_IOAudioDevice);
    const uint32_t eng_size = kpi_OSMetaClass_getClassSize(&kpi_gMetaClass_IOAudioEngine);
    const uint32_t strm_size = kpi_OSMetaClass_getClassSize(&kpi_gMetaClass_IOAudioStream);
    klog("[MALUM-AUDIO] class sizes: IOAudioDevice=0x%x IOAudioEngine=0x%x IOAudioStream=0x%x\n", dev_size,
         eng_size, strm_size);
    if (dev_size != 0xe0u || eng_size != 0x118u || strm_size != 0x150u) {
        klog("[MALUM-AUDIO] unexpected IOAudioFamily class sizes; aborting registration\n");
        return false;
    }

    /* Spec 2.3 step 3: bracket subclass metaclass registration. */
    void *load_handle = kpi_OSMetaClass_preModLoad("com.apple.iokit.IOAudioFamily");
    if (!load_handle) {
        klog("[MALUM-AUDIO] preModLoad failed\n");
        return false;
    }
    const bool meta_ok =
        g_dev_meta.init("MalumHdmiAudioDevice", &kpi_gMetaClass_IOAudioDevice, 0xe0u, null_alloc_factory) &&
        g_eng_meta.init("MalumHdmiAudioEngine", &kpi_gMetaClass_IOAudioEngine, 0x118u, null_alloc_factory);
    kpi_OSMetaClass_postModLoad(load_handle);
    if (!meta_ok) {
        klog("[MALUM-AUDIO] subclass metaclass registration failed\n");
        return false;
    }

    /* Spec 2.3 step 4: clone the base vtables and override the required slots. */
    g_dev_vtable = clone_vtable(kpi_vtable_IOAudioDevice, kpi::kVtableSlotsIOAudioDevice);
    g_eng_vtable = clone_vtable(kpi_vtable_IOAudioEngine, kpi::kVtableSlotsIOAudioEngine);
    if (!g_dev_vtable || !g_eng_vtable) {
        klog("[MALUM-AUDIO] vtable clone allocation failed\n");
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
    klog("[MALUM-AUDIO] IOAudioDevice/IOAudioEngine vtables patched (%u / %u slots)\n",
         kpi::kVtableSlotsIOAudioDevice, kpi::kVtableSlotsIOAudioEngine);

    /* Engine control block (the IOAudioEngine instance itself is fixed-size). */
    auto *es = static_cast<engine_state *>(kpi_IOMallocData(sizeof(engine_state)));
    if (!es) {
        klog("[MALUM-AUDIO] engine control block allocation failed\n");
        return false;
    }
    mem_zero(es, sizeof(engine_state));
    es->sample_rate_hz = calc::preferred_rate(hw_sink_rate_mask());
    if (es->sample_rate_hz == 0u) {
        klog("[MALUM-AUDIO] engine control block: sink advertises no LPCM rate\n");
        return false;
    }
    g_eng = es;

    /* Spec 3.5: obtain IOResources, construct/initialize/attach/start/publish. */
    IOService *resources = kpi_IOService_getResourceService();
    if (!resources) {
        klog("[MALUM-AUDIO] IOResources unavailable\n");
        return false;
    }
    /* Typed from the start: kpi_IOService_attach/detach/registerService take
     * IOService*, while the ctor/init/start KPIs take void* and accept this
     * pointer unchanged (implicit conversion). */
    IOService *device = reinterpret_cast<IOService *>(kpi_IOMallocData(0xe0u));
    if (!device) {
        klog("[MALUM-AUDIO] IOAudioDevice instance allocation failed\n");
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
        klog("[MALUM-AUDIO] IOAudioDevice init failed\n");
        ok = false;
    } else if (!kpi_IOService_attach(device, resources)) {
        klog("[MALUM-AUDIO] IOAudioDevice attach to IOResources failed\n");
        ok = false;
    } else {
        attached = true;
        kpi_IORegistryEntry_setName(device, "MalumHdmiAudioDevice", kpi_gIOServicePlane);
        kpi_IORegistryEntry_setPropStr(device, "compatible", compatible ? compatible : "brcm,bcm2712-hdmi");
        if (!kpi_IOAudioDevice_start(device, resources)) {
            klog("[MALUM-AUDIO] IOAudioDevice start failed\n");
            ok = false;
        } else {
            kpi_IOService_registerService(device, 0u);
            klog("[MALUM-AUDIO] IOAudioDevice registered: compatible \"%s\", sink \"%s\"\n",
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

} // namespace malum::hdmi_audio