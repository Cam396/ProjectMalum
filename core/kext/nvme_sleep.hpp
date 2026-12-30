// SPDX-License-Identifier: MIT
#pragma once
/* NVMe sleep/wake power-state transitions. Implemented in nvme_sleep.cpp (RX2). */

namespace malum::nvme_sleep {

/* Flush cache, then enter the deepest eligible non-operational power state (if enabled). */
void will_sleep() noexcept;

/* Return to power state 0 and read it back via Get Features before post-wake I/O. */
void did_wake() noexcept;

} // namespace malum::nvme_sleep
