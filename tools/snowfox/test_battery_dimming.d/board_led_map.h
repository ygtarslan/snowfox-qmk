// SPDX-License-Identifier: GPL-2.0-or-later
/* Board LED map and points for the native battery-dimming integration test.
 * Derived from keyboards/kemove/snowfox/v1_5/keyboard.json at 09f1bf8b
 * (v0.9.8): 8 x 9 matrix, 61 LEDs, 11 NO_LED holes. Matrix coordinates match
 * the checked Phase 02.1 fixture board_led_map.h byte for byte. This file is
 * fixture support, not firmware. tests/test_battery_dimming_fixture.py checks
 * it against keyboard.json. */
#pragma once

#define SNOWFOX_BOARD_MATRIX_ROWS 8
#define SNOWFOX_BOARD_MATRIX_COLS 9
#define SNOWFOX_BOARD_LED_COUNT 61

#define SNOWFOX_BOARD_LED_ROW_0 { 0, 1, 2, 3, 4, 5, 6, 7, 8 }
#define SNOWFOX_BOARD_LED_ROW_1 { 14, 15, 16, 17, 18, 19, 20, 21, 22 }
#define SNOWFOX_BOARD_LED_ROW_2 { 28, 29, 30, 31, 32, 33, 34, 35, 36 }
#define SNOWFOX_BOARD_LED_ROW_3 { 41, NO_LED, 42, 43, 44, 45, 46, 47, 48 }
#define SNOWFOX_BOARD_LED_ROW_4 { 53, NO_LED, 54, 50, 51, 55, NO_LED, 59, NO_LED }
#define SNOWFOX_BOARD_LED_ROW_5 { 9, 10, 11, 12, 13, NO_LED, 56, 58, 57 }
#define SNOWFOX_BOARD_LED_ROW_6 { 23, 24, 25, 27, 38, NO_LED, NO_LED, 60, NO_LED }
#define SNOWFOX_BOARD_LED_ROW_7 { 39, 37, 26, 49, 52, NO_LED, NO_LED, 40, NO_LED }

_Static_assert(SNOWFOX_BOARD_MATRIX_ROWS == MATRIX_ROWS, "board rows disagree with fake quantum.h");
_Static_assert(SNOWFOX_BOARD_MATRIX_COLS == MATRIX_COLS, "board columns disagree with fake quantum.h");
_Static_assert(SNOWFOX_BOARD_LED_COUNT == RGB_MATRIX_LED_COUNT, "board LED count disagrees with fake quantum.h");

const led_config_t g_led_config = {
    .matrix_co = {
        SNOWFOX_BOARD_LED_ROW_0,
        SNOWFOX_BOARD_LED_ROW_1,
        SNOWFOX_BOARD_LED_ROW_2,
        SNOWFOX_BOARD_LED_ROW_3,
        SNOWFOX_BOARD_LED_ROW_4,
        SNOWFOX_BOARD_LED_ROW_5,
        SNOWFOX_BOARD_LED_ROW_6,
        SNOWFOX_BOARD_LED_ROW_7,
    },
    .point = {
        { 0, 0 },
        { 16, 0 },
        { 32, 0 },
        { 48, 0 },
        { 64, 0 },
        { 80, 0 },
        { 96, 0 },
        { 112, 0 },
        { 128, 0 },
        { 144, 0 },
        { 160, 0 },
        { 176, 0 },
        { 192, 0 },
        { 216, 0 },
        { 4, 16 },
        { 24, 16 },
        { 40, 16 },
        { 56, 16 },
        { 72, 16 },
        { 88, 16 },
        { 104, 16 },
        { 120, 16 },
        { 136, 16 },
        { 152, 16 },
        { 168, 16 },
        { 184, 16 },
        { 200, 16 },
        { 220, 16 },
        { 6, 32 },
        { 28, 32 },
        { 44, 32 },
        { 60, 32 },
        { 76, 32 },
        { 92, 32 },
        { 108, 32 },
        { 124, 32 },
        { 140, 32 },
        { 156, 32 },
        { 172, 32 },
        { 188, 32 },
        { 214, 32 },
        { 10, 48 },
        { 36, 48 },
        { 52, 48 },
        { 68, 48 },
        { 84, 48 },
        { 100, 48 },
        { 116, 48 },
        { 132, 48 },
        { 148, 48 },
        { 164, 48 },
        { 180, 48 },
        { 210, 48 },
        { 2, 64 },
        { 22, 64 },
        { 42, 64 },
        { 102, 64 },
        { 162, 64 },
        { 182, 64 },
        { 202, 64 },
        { 222, 64 },
    },
    .flags = {
        4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 1, 4,
        4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 4, 9, 4, 4, 4,
        4, 4, 4, 4, 4, 4, 4, 4, 4, 1, 4, 4, 4, 4, 4, 4,
        4, 4, 4, 4, 1, 1, 1, 1, 4, 1, 1, 1, 1,
    },
};
