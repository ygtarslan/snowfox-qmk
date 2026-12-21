// SPDX-License-Identifier: GPL-2.0-or-later
// Minimal util.h for the Phase 06 native handoff harness.
#pragma once

#include <stdint.h>
#include "compiler_support.h"

#ifndef MIN
#    define MIN(x, y) (((x) < (y)) ? (x) : (y))
#endif
#ifndef MAX
#    define MAX(x, y) (((x) > (y)) ? (x) : (y))
#endif
#ifndef ARRAY_SIZE
#    define ARRAY_SIZE(array) (sizeof(array) / sizeof((array)[0]))
#endif

// Matches quantum/bitwise.c biton(): highest set bit index, 0 if none.
static inline uint8_t biton(uint8_t bits) {
    uint8_t n = 0;
    if (bits >> 4) {
        bits >>= 4;
        n += 4;
    }
    if (bits >> 2) {
        bits >>= 2;
        n += 2;
    }
    if (bits >> 1) {
        bits >>= 1;
        n += 1;
    }
    return n;
}
