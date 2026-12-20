#pragma once
/* BCM2712 HDMI audio output (IOAudioFamily device), clean-room implementation.
 * Interface used by the display driver and the boot entry point. See docs/CLEANROOM-HDMI-AUDIO.md. */

#include <stddef.h>
#include <stdint.h>

namespace malum::hdmi_audio {

/* True when the boot-arg malum_hdmi_audio=1 is set. Default off: every other function is then a no-op
 * and register_device() returns false without touching hardware. */
bool enabled() noexcept;

/* Called once by the display driver during display registration, before its hot-plug thread starts,
 * with the EDID the firmware used for the boot output. port = HDMI port index (0 or 1), edid/length =
 * raw EDID bytes (base block plus extensions; length may be 0, and bytes past the last whole 128-byte
 * block are to be ignored; the pointer is only valid during the call), hvs_version = low
 * byte of the HVS version register, monitor = sink product name from the EDID, or nullptr. */
void capture_boot_sink(uint32_t port, const uint8_t *edid, size_t length, uint32_t hvs_version,
                       const char *monitor) noexcept;

/* Called by the display driver whenever the HDMI link may stop carrying the current stream: unplug,
 * mode change, or framebuffer reallocation. Must be safe from any thread and must not block. */
void invalidate_link() noexcept;

/* Called by the display driver after a (re)connected sink is live again on port, with its EDID. */
void reconnect_sink(uint32_t port, const uint8_t *edid, size_t length) noexcept;

/* Called once by the boot entry point (after the display driver is up). Creates and registers the
 * IOAudioFamily device and engine. Returns true when the device was published. */
bool register_device() noexcept;

} // namespace malum::hdmi_audio
