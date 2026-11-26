#ifndef RAVYN_PROVIDER_CALLBACK_PAC_H
#define RAVYN_PROVIDER_CALLBACK_PAC_H

#include "native-policy-pac.h"

static inline uintptr_t
rvn_provider_callback(uintptr_t encoded, uintptr_t diversity,
    uintptr_t text_begin, uintptr_t text_end)
{
    uintptr_t raw = encoded;
    __asm__ volatile(".arch_extension pauth\n\txpaci %0" : "+r"(raw));
    if ((raw & 3) || !native_contains(raw, 4, text_begin, text_end)) {
        return 0;
    }

    __asm__ volatile(".arch_extension pauth\n\tautia %0, %1"
        : "+r"(encoded) : "r"(diversity));
    return encoded == raw ? encoded : 0;
}

#endif
