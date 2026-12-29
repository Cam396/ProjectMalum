// SPDX-License-Identifier: MIT
/* Sleep on the Pi 5: what drivers see. The waiting itself is done by the EL2 stub
 * (boards/raspberry-pi-5/boot/malum_sleep.h); this is the kext's side. Off unless malum_sleep=1. */
#pragma once
#include <stdint.h>

namespace malum::sleep {

/* How the Pi waits. Drivers ask, so that a deeper kind can be added later: in the light kind every
 * device keeps its power and state. Deep (suspend to RAM) does not exist yet. */
enum class Kind : uint32_t { None = 0, Light = 1, Deep = 2 };

/* Why the last sleep ended. The values are those of the EL2 stub. */
enum class Reason : uint32_t { Never = 0, Button = 1, Interrupt = 2, Time = 3, Network = 4 };

/* A driver that has something to do around sleep. All pointers except name may be null.
 * ready: false means this driver can't sleep; it says why in the log, and the Pi then stays awake.
 * will_sleep: before the cores go down, may block. did_wake: after wake, may block. */
struct Hook {
    const char *name;
    bool (*ready)(Kind kind) noexcept;
    void (*will_sleep)(Kind kind) noexcept;
    void (*did_wake)(Kind kind, Reason reason) noexcept;
};

/* True if malum_sleep=1 is in the boot arguments or cmdline.txt. */
bool requested() noexcept;
/* Register before enable(). False if the table is full or enable() has already run. */
bool add_hook(const Hook &hook) noexcept;
/* Once the startup disk is found: asks every hook, and only if all are ready lets macOS sleep. */
void enable() noexcept;
/* A shared GIC interrupt whose arrival ends a sleep. */
bool add_wake_spi(uint32_t intid) noexcept;
/* Wake at this value of the physical counter (CNTPCT_EL0); 0 for no time. Holds for one sleep. */
void set_wake_time(uint64_t counter) noexcept;

} // namespace malum::sleep
