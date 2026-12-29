#pragma once
/* Wake on LAN: a power-off by macOS becomes a restart into the listener of stage 1 (stage1_wol.c says how).
 * Off unless `malum_wol=1` is in cmdline.txt or the boot-args. */

#include "display_scanout_ring.hpp"

namespace malum::wol {

/* cmdline.txt wins over the boot-args; there, `2` turns a packed `1` off again. */
constexpr bool wanted(const char *boot_args, const char *cmdline) noexcept {
    const unsigned here = display::ring::digit_arg(cmdline, "malum_wol=", '1', '2');
    return (here ? here : display::ring::digit_arg(boot_args, "malum_wol=", '1', '2')) == 1u;
}

/* At startup: maps the place of the note and looks up the Ethernet address, both only if wanted. */
void prepare() noexcept;

/* The very last step of a power-off, with everything flushed and stopped. Doesn't return if Wake on LAN is on and the
 * firmware restarts the Pi; otherwise the power-off goes on. */
void before_power_off() noexcept;

} // namespace malum::wol
