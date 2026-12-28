#pragma once
/* Room for veneers (flagm_veneer.h) in the programs that need them.
 *
 * Some programs for Apple silicon bring code that was translated from x86 and turns the carry round with CFINV after most
 * comparisons. The Witcher 2 spent four fifths of its busiest threads' time at the exceptions of it. The EL1 shim puts a
 * branch in its place, and what that goes to has to lie within 128 MB: memory of the program's own, which this adds. */

#include "flagm_veneer.h"

namespace malum::flagm_veneers {

inline constexpr uint64_t kPoolBytes = 256u * 1024u;
inline constexpr uint64_t kSlotBytes = FV_WORDS * 4u;
inline constexpr uint32_t kSlots = kPoolBytes / kSlotBytes;
inline constexpr uint64_t kReach = FV_REACH;
inline constexpr uint64_t kStep = 0x100000u;

/* May code at pc branch to all of a pool at base, and that back? */
constexpr bool in_reach(uint64_t pc, uint64_t base) noexcept {
    const uint64_t end = base + kPoolBytes;
    return base < pc ? pc + 4u - base < kReach : end - pc < kReach;
}

/* Where to look for a free place, nearest first, in step 0 to kSteps - 1. 0 is none. */
inline constexpr uint32_t kSteps = 2u * static_cast<uint32_t>(kReach / kStep);
constexpr uint64_t candidate(uint64_t pc, uint32_t step) noexcept {
    const uint64_t here = pc & ~(kStep - 1u), away = ((step + 1u) / 2u) * kStep;
    if (step & 1u) return away <= here ? here - away : 0u;
    return here + away;
}

/* A free slot that code at pc in the current program can branch to, and in code[] the veneer for the instruction w there, which the
 * shim is to write; or 0. Runs in the thread that trapped, called by the
 * shim with interrupts off; it allows them and can sleep. */
uint64_t slot(uint64_t pc, uint32_t w, uint32_t code[FV_WORDS]) noexcept;

/* Before user code runs. False if there is no memory. */
bool start() noexcept;

} // namespace malum::flagm_veneers
