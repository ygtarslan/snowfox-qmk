// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <stdbool.h>

// Opt-in contract for boards with a checked EEPROM driver and a recovery task.
// The fault remains latched until restart. Recovery runs in the main thread.
#ifdef EEPROM_DRIVER_FAULT_RECOVERY
bool eeprom_driver_faulted(void);
void eeprom_driver_startup_complete(void);
void eeprom_driver_recovery_task(void);
void eeprom_driver_usb_report(void);
#endif
