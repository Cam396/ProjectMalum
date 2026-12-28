#pragma once
/* Whether an address is in code that JavaScriptCore has generated in one of Apple's programs (malum-xlate/frint_site.h). */

#include <stdint.h>

namespace malum::jit_code {

/* pc: what the current program has just executed. The program has marked the memory around it for generated JavaScript
 * (VM_MEMORY_JAVASCRIPT_JIT_EXECUTABLE_ALLOCATOR). That alone is not enough: it cannot write to that memory at this address, and a
 * program that wants to could put the mark on a library that others have mapped, too. So it has to be one of Apple's own.
 * Called by the EL1 shim in the thread that trapped, with interrupts off; it allows them and can sleep. */
bool generated(uint64_t pc) noexcept;

/* Before user code runs. False if there is no memory. */
bool start() noexcept;

} // namespace malum::jit_code
