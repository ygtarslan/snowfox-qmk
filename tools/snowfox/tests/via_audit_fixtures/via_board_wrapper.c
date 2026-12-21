// SPDX-License-Identifier: GPL-2.0-or-later
/* Compiles the real board VIA handler with the full Snowfox VIA feature set. */
#define QMK_KEYBOARD_H "qmk_keyboard.h"
#define VIA_ENABLE 1
#define NKRO_ENABLE 1
#define RGB_MATRIX_ENABLE 1
#define BLUETOOTH_ENABLE 1
#include "via_board.c"
