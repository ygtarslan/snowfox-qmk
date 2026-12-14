// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

// Keep the installed firmware's first 2 KiB separate for rollback.
// The LPC11U35 reserves the final 64 bytes.
#define EEPROM_SIZE 1984

// Bump only when the persistent VIA layout changes.
#define VIA_EEPROM_SIGNATURE 0x534601u
#define VIA_FIRMWARE_VERSION 1u

#define RAW_IN_CAPACITY 2
#define RAW_OUT_CAPACITY 2
#define SHARED_IN_CAPACITY 2

#define RGB_MATRIX_KEYPRESSES
#define RGB_MATRIX_LED_PROCESS_LIMIT 12
