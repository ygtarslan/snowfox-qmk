// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <stdint.h>

// Settings writes so far. Each one holds interrupts off long enough to lose
// millisecond ticks.
extern uint16_t snowfox_eeprom_writes;
