// SPDX-License-Identifier: GPL-2.0-or-later
#include <hal.h>
#include <stdbool.h>

#include "watchdog.h"

enum {
    WDT_ENABLE = 1u << 0,
    WDT_RESET  = 1u << 1,
    // The watchdog counts the 12 MHz internal oscillator divided by four.
    WDT_TICKS_PER_SECOND = 3000000,
    TIMEOUT_SECONDS      = 4,
    IRC_POWER_DOWN_BITS  = 3, // PDRUNCFG: IRCOUT_PD and IRC_PD.
};

static bool armed;

void snowfox_watchdog_feed(void) {
    if (!armed) {
        return;
    }
    // Nothing may touch the watchdog between the two halves of a feed.
    const uint32_t interrupt_state = __get_PRIMASK();
    __disable_irq();
    LPC_WWDT->FEED = 0xAA;
    LPC_WWDT->FEED = 0x55;
    __set_PRIMASK(interrupt_state);
}

// Only a reset stops the watchdog again, so a restart into the loader is safe.
void snowfox_watchdog_start(void) {
    LPC_SYSCON->PDRUNCFG &= ~(uint32_t)IRC_POWER_DOWN_BITS;
    LPC_SYSCON->SYSAHBCLKCTRL |= SYSCON_SYSAHBCLKCTRL_WWDT;
    LPC_WWDT->CLKSEL = 0; // Internal oscillator.
    LPC_WWDT->TC     = TIMEOUT_SECONDS * WDT_TICKS_PER_SECOND;
    LPC_WWDT->MOD    = WDT_ENABLE | WDT_RESET;
    armed            = true;
    snowfox_watchdog_feed();
}
