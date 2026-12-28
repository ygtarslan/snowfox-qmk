// SPDX-License-Identifier: GPL-2.0-or-later
// Fake QMK perimeter for the Snowfox EEPROM fault recovery test.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MATRIX_ROWS 8
typedef uint16_t matrix_row_t;
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

enum { REPORT_ID_KEYBOARD = 1, REPORT_ID_SYSTEM = 3, REPORT_ID_CONSUMER = 4, REPORT_ID_NKRO = 6 };
typedef struct { uint8_t report_id, mods, reserved, keys[6]; } report_keyboard_t;
typedef struct { uint8_t report_id, mods, bits[30]; } report_nkro_t;
typedef struct __attribute__((packed)) { uint8_t report_id; uint16_t usage; } report_extra_t;

uint32_t timer_read32(void);
uint32_t timer_elapsed32(uint32_t timestamp);
void     wait_ms(uint32_t ms);
