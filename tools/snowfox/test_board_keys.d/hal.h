// SPDX-License-Identifier: GPL-2.0-or-later
// Fake watchdog and clock registers for the Snowfox board test.
#pragma once

#include <stdint.h>

typedef struct {
    uint32_t MOD, TC, FEED, TV, CLKSEL, WARNINT, WINDOW;
} fake_wwdt_t;
typedef struct {
    uint32_t PDRUNCFG, SYSAHBCLKCTRL;
} fake_syscon_t;
extern fake_wwdt_t   fake_wwdt;
extern fake_syscon_t fake_syscon;
#define LPC_WWDT (&fake_wwdt)
#define LPC_SYSCON (&fake_syscon)
#define SYSCON_SYSAHBCLKCTRL_WWDT (1u << 15)

static inline uint32_t __get_PRIMASK(void) { return 0; }
static inline void     __set_PRIMASK(uint32_t value) { (void)value; }
static inline void     __disable_irq(void) {}
