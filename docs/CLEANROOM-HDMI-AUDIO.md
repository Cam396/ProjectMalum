# HDMI audio driver: clean-room provenance

`malum-kext/hdmi_audio_hw.cpp`, `malum-kext/hdmi_audio_engine.cpp` and `malum-kext/hdmi_audio_calc.hpp` (plus the
internal header they share) drive BCM2712 HDMI audio: the MAI audio formatter, Audio Clock Regeneration, the
Audio InfoFrame in packet RAM, a cyclic DMA40 channel feeding IEC 60958 subframes, and an IOAudioFamily device
and engine for CoreAudio. All of them are original MIT code written under a clean-room process.
`malum-kext/hdmi_audio_bcm2712.hpp` is the interface the display driver and the boot entry point call.

The driver is opt-in: boot with `malum_hdmi_audio=1`. `malum_hdmi_audio_thr=<value>` overrides the MAI FIFO
threshold register for tuning.

## Why
- The previous HDMI audio driver (ported from Pectin in December 2026) was found to follow the Linux `vc4_hdmi`
  and `bcm2835-dma` drivers, which are GPL-2.0, more closely than Malum (MIT) allows.
- It was removed from `main` on 2026-12-18 and this rewrite replaces it.

## Process
1. **Specification.** One party (the specification writer) read the removed driver and the Linux sources and
   wrote a functional specification in prose and tables, with no code: register map, required hardware state,
   formulas, the InfoFrame and DMA contracts, the IOAudioFamily integration, error handling and test vectors.
   Tuning values from the old drivers (FIFO thresholds, poll and stall periods, the playback sample offset) were
   left out on purpose and replaced by the constraints a correct value has to meet, so the implementer chose
   them independently.
2. **Implementation.** A separate implementer wrote the new code in an isolated workspace with no access to the
   removed driver, the Linux sources, the Malum repository or the network. Its only inputs were:
   - the specification;
   - the interface header;
   - Malum's own helper headers (`vma2_kpi.hpp` with its generated slot table, `malum_platform.hpp`,
     `board_info.hpp`, `firmware_fdt.hpp`).

   Feedback to the implementer was limited to compiler errors, test results and references to sections of the
   specification.
3. **Verification.**
   - The implementation was checked for copying against a list of identifiers, comment and log phrases and
     code-shape fingerprints taken from the removed driver and the Linux sources, and for identifiers that occur
     only in those sources.
   - Function was checked with host tests built from the specification's test vectors
     (`tests/hdmi_audio_calc_test.cpp`) and the kext build with its exact flags.
4. **Integration.** The implementer's files were copied in unchanged apart from formatting with the
   repository's clang-format style. The host test was renamed to `tests/hdmi_audio_calc_test.cpp`.
5. **Hardware feedback.** The first Pi 5 boot panicked inside `IOAudioDevice::activateAudioEngine`: the engine
   reached `IOService::attach` before `IOAudioEngine::init` had created its registry table. The fix went through
   the same loop. The specification writer added the init requirement and the disposal rules to the
   specification as ABI facts taken from the kernelcache, and the implementer got the panic log plus section
   numbers and made the fix (round 5). `tests/test_hdmi_audio_lifecycle.py` checks the ordering in the source.
   The next boot registered the device, but the first playback stalled: the MAI registers were addressed from
   the HD block base instead of the port's MAI window, and the LPCM format code sat in the wrong field. The
   implementer got the serial log plus section numbers and fixed both (round 6). New host tests check every MAI
   register address against the port window and the format word for every rate.
   With playback running, Core Audio kept re-anchoring and reported loop timestamps that did not increase.
   The loop count was also about three times too high. The cause was the loop tracking rule, which counted
   any backward step of the polled DMA position as a ring wrap. The specification writer replaced it with
   forward-distance wrap detection and strictly increasing loop timestamps, and added a periodic rate
   diagnostic. Following the owner's request, the same revisions specified a software volume and mute control
   (177 steps, 0 to -66.2 dB) and the Malum names (`malum::hdmi_audio`, `[MALUM-AUDIO]`,
   `MalumHdmiAudioDevice` / `MalumHdmiAudioEngine`). The implementer made both changes (round 7), and the
   host tests cover the wrap, timestamp and gain rules.
   On the next boot the engine stopped 0.4 s after starting, and nothing was audible. The DMA source pointer
   and remaining length still agreed with each other, while the MAI FIFO read full and overflowed and the
   DMA request stayed asserted. From that evidence the specification writer established that the MAI FIFO
   holds 32 entries, so the implementer's default refill threshold of 48 could never be reached and the
   transfer ran unpaced. The revised specification bounds the thresholds by the FIFO size and applies the
   device tree's burst flag. It also separates a stalled DMA from a moving DMA whose position cannot be
   trusted, measures the transfer rate over a 750 us window, and adds a one-shot start diagnostic that
   logs the raw DMA and MAI registers. The implementer chose new thresholds and made the changes (round 8).

The full record is kept by the maintainer: specification, isolation configuration, prompts, transcripts,
workspace history, copy-check outputs and hash manifests. It is available on request for licensing review.
