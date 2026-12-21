// SPDX-License-Identifier: GPL-2.0-or-later
/* Board LED map for the native battery-warning integration test.
 *
 * Derived from keyboards/kemove/snowfox/v1_5/keyboard.json rgb_matrix.layout
 * at revision 09f1bf8b (v0.9.8): 8 matrix rows x 9 columns, 61 LEDs. The
 * generated src/info_config.h (MATRIX_ROWS 8, MATRIX_COLS 9,
 * RGB_MATRIX_LED_COUNT 61) and src/default_keyboard.c g_led_config.matrix_co
 * corroborate this table byte for byte.
 *
 * tools/snowfox/tests/test_battery_warning_fixture.py parses this header and
 * fails when it drifts from keyboard.json. The integration test also checks
 * the 11 NO_LED holes, uniqueness, bounds and the named v0.9.8 destinations
 * from independent literals. This file is fixture support, not firmware.
 */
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
};
